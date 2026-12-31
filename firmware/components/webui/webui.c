#include "webui.h"
#include "sdkconfig.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "i18n.h"
#include "wifi.h"
#include "board.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "board_config.h"
#include "esp_idf_version.h"
#include "storage.h"
#include "logbuf.h"
#include "activity.h"
#include "telephony.h"
#include "recorder.h"
#include "prompts.h"
#include "dialplan.h"
#include "voip.h"
#include "rtp.h"
#include "voip_prov.h"
#include "homecall.h"
#include "localcall.h"
#include "autoupdate.h"
#include "bt_companion.h"
#include "bt401.h"
#include "selftest.h"
#include "multipart.h"
#include "audio_convert.h"
#include "logctl.h"
#include "audio.h"
#include "ag1170.h"
#include "tones.h"
#include "tone_regions.h"
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"
#include "aec.h"
#include "es8388.h"
#include "sdcard.h"
#include "idle_power.h"
#include "esp_timer.h"
#include "esp_rom_crc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>
#include "webauth.h"
#include "webhook.h"
#include "mqtt_ha.h"
#include "osc.h"
#include "payphone.h"
#include "payphone_types.h"
#include "coinboard.h"
#include "callcap.h"
#include "livestream.h"
#include "weather.h"
#include "flashbench.h"
#include "auxpins.h"
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "mbedtls/base64.h"
#include "hunt.h"
#include "phrases.h"

static const char *TAG = "webui";

/* Same bound player.c's playback path uses (HEADER_SCAN_BYTES) -- covers
 * real-world files with extra chunks before "data" (macOS afconvert pads
 * with a "FLLR" filler chunk, observed pushing the data chunk out to
 * ~4096 bytes; this project's own operator.wav is generated that way).
 * Always heap-allocate this, never a stack array: 8KB inline blew the
 * httpd task's stack once already (see the "Stack protection fault" this
 * project hit building the multipart reader), and every caller here already
 * has other locals plus a caller frame on top of it. */
#define UPLOAD_HEADER_SCAN_BYTES 8192
#define MEDIA_UPLOAD_MAX_BYTES (2 * 1024 * 1024) /* generous for short prompt/clip audio */

/* Small first-try read size for wav_duration_str()'s duration scan
 * specifically (a different, much smaller job than the conversion-time
 * scan above) -- most files in this project's own storage have a plain
 * ~44-byte canonical WAV header, so this is normally enough on the first
 * try. Falls back to UPLOAD_HEADER_SCAN_BYTES's full read when it isn't
 * (see wav_duration_str()'s doc comment for why that fallback has to
 * exist, not just might). */
#define WAV_DURATION_SCAN_BYTES 512

/* Per-backend cap on how many files storage_list_sd()/storage_list_internal()
 * return to any one listing (Storage tab, Recordings page, /api/recordings,
 * media_handler's existence check). Past this many files on one backend,
 * the extra ones don't paginate -- there's no "next page" UI -- they just
 * silently don't appear (and, for media_handler specifically, silently
 * 404 if you already have a direct link to one). 100 is comfortable
 * headroom over any realistic personal-use file count; the arrays sized to
 * it are heap-allocated everywhere (see each call site), never stack --
 * this project has hit a real httpd-task stack overflow from smaller
 * stack-allocated storage_entry_t arrays once already (see
 * UPLOAD_HEADER_SCAN_BYTES's doc comment above and this file's own
 * "append_file_select()" removal note). */
#define STORAGE_LIST_MAX 100
#define MEMORY_MAP_MAX_PARTS 16

/* Human-readable size: "4.19 MB", "188.7 kB", "0 B" (decimal units, matching
 * how flash/card sizes are marketed). Writes into `out` and returns it so it
 * can be used inline as an snprintf argument. Caller supplies one buffer per
 * value shown (they're all live at once inside a single snprintf). */
static const char *fmt_bytes(uint64_t n, char *out, size_t outsz)
{
    /* GB tier added once storage.c started reporting real microSD capacity
     * (storage.h) -- internal flash never gets remotely close to it, but an
     * SD card in the tens of GB rendering as "14900.00 MB" was silly. */
    if (n >= 1000000000ULL)      snprintf(out, outsz, "%.2f GB", (double)n / 1e9);
    else if (n >= 1000000ULL)    snprintf(out, outsz, "%.2f MB", (double)n / 1e6);
    else if (n >= 1000ULL)       snprintf(out, outsz, "%.1f kB", (double)n / 1e3);
    else                         snprintf(out, outsz, "%u B", (unsigned)n);
    return out;
}

/* Defined below (near where /guide's cards used to live) -- forward-declared
 * here so the settings-tab renderers, which come first in this file, can
 * reuse the same dial-code-row markup instead of duplicating it. */
static int append_guide_row(char *buf, size_t cap, int off, const char *code,
                             const char *desc, int pill);

/* Defined below, next to append_guide_row() -- the dial-guide card set
 * (formerly its own /guide page) is now rendered inline on the Status page
 * (index_handler, earlier in this file than its definition). */
static int append_dialguide_cards(char *buf, size_t cap, int off,
                                   dialplan_entry_info_t *entries, size_t n);

/* Defined below, near append_log_panel() -- same visual structure, sourced
 * from activity_get() instead of logbuf_snapshot(). */
static int append_activity_panel(char *buf, size_t cap, int off);

/* Defined below (near the Settings -> Storage section it was written for) --
 * forward-declared here so recordings_page_handler(), earlier in the file,
 * can reuse it instead of hand-rolling its own near-duplicate table. */
static int append_storage_table(char *buf, size_t cap, int off,
                                storage_entry_t *entries, size_t n,
                                const char *name_prefix, bool show_recorded,
                                const char *return_to);

/* Defined below -- forward-declared here so append_activity_panel() (which
 * needs it to escape possibly remote-supplied caller ID text, and is
 * defined earlier in the file, right after append_log_panel()) can call it. */
static void html_escape(const char *in, char *out, size_t outsz);
static bool form_field(const char *body, const char *key, char *out, size_t out_len);
static bool read_form_body(httpd_req_t *req, char *buf, size_t cap);

/* ---- small shared helpers ---- */

/* The words for a dial code refused as a conflict: what it ran into
 * (dialplan_conflict_text()). Valid until the next call. */
static const char *code_clash_text(void)
{
    static char msg[160];
    const char *what = dialplan_conflict_text();
    if (what[0]) snprintf(msg, sizeof(msg), "%c%s uses it", toupper((unsigned char)what[0]), what + 1);
    else strlcpy(msg, "that code conflicts with an existing one", sizeof(msg));
    return msg;
}

/* Appends printf-style text at buf+off and returns the new offset, exactly
 * like `off += snprintf(...)`: the return keeps growing past cap when the
 * text doesn't fit, which is how page builders notice they need a bigger
 * buffer. Never writes past cap, even when off already has. */
static int appendf(char *buf, size_t cap, int off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
/* ---- streamed pages ----
 * A page used to be built whole in one allocation, sized per tab (up to
 * ~50 KB for Diagnostics), then sent. With the SD card mounted the board idles
 * at ~67 KB free, and a browser loading a few pages at once took the heap's
 * low-water mark to 4 KB -- a few KB from failures in Wi-Fi/lwIP.
 *
 * Now a page is rendered through a PAGE_CHUNK buffer and sent as a chunked
 * response as it fills. Callers don't change: they keep calling
 * appendf(buf, cap, off, ...) with `buf` = the stream's buffer and
 * cap = PAGE_VIRTUAL_CAP. `off` stays the running total of bytes produced, so
 * the existing "is there room left" guards (off < cap) keep passing. Only
 * writes aimed at the stream's own buffer are streamed: builders that use
 * appendf on a small local string (option lists etc.) work as before. One
 * stream at a time, which is all the single-task web server needs. */
#define PAGE_CHUNK       4096
#define PAGE_VIRTUAL_CAP (1u << 24)

typedef struct {
    httpd_req_t *req;
    char        *buf;
    size_t       len;     /* bytes waiting in buf */
    size_t       sent;
    bool         failed;  /* the client went away: keep rendering, send nothing */
    int64_t      t0_us, first_us;  /* started / first data handed to the network, for slow-page log */
    uint32_t     waited_ms;        /* spent in page_wait_for_memory() */
    uint32_t     low;              /* least free RAM seen while sending */
} page_stream_t;

static page_stream_t *s_ps;

/* Bumped by every long transfer (page chunks, downloads, uploads), so the
 * watchdog can tell "busy sending a big file to a slow phone" from "stuck".
 * Also bumped from multipart.c. */
volatile uint32_t g_webui_progress;
/* A format or a tidy-up of the storage keeps the web server's task busy for minutes, in one call that can't
 * report progress: electrical's took over 100 s, and the watchdog restarted it before the hidden files were
 * written back (2026-12-25). The watchdog leaves the server alone until this time (0 = no such job). */
static volatile int64_t s_long_job_until_us;
#define LONG_JOB_MAX_US (10 * 60 * 1000000LL)

/* Short of memory: wait for what's already sent to leave (its copies in TCP and Wi-Fi are freed as the browser
 * confirms them) before adding more. Before a page starts, also let a TLS connection finish (aec.h). Bounded per page,
 * so a page that can't be helped is still sent. */
#define PAGE_LOW_FREE    (24 * 1024)
#define PAGE_WAIT_MAX_MS 6000

static void page_wait_for_memory(bool starting)
{
    for (;;) {
        uint32_t f = esp_get_free_heap_size();
        if (f < s_ps->low) s_ps->low = f;
        if ((f >= PAGE_LOW_FREE && !(starting && mem_tls_in_the_way())) || s_ps->waited_ms >= PAGE_WAIT_MAX_MS) return;
        vTaskDelay(pdMS_TO_TICKS(20));
        s_ps->waited_ms += 20;
        g_webui_progress++;
    }
}

static void page_stream_send(const char *data, size_t len)
{
    if (s_ps->failed || len == 0) return;
    page_wait_for_memory(false);
    if (!s_ps->first_us) s_ps->first_us = esp_timer_get_time();
    if (httpd_resp_send_chunk(s_ps->req, data, len) != ESP_OK) { s_ps->failed = true; wifi_link_send_failed(); }
    else { s_ps->sent += len; g_webui_progress++; }
}

static void page_stream_flush(void)
{
    page_stream_send(s_ps->buf, s_ps->len);
    s_ps->len = 0;
}

/* Content type and other headers must be set before this. `buf` must hold
 * PAGE_CHUNK bytes. */
static void page_stream_begin(page_stream_t *ps, httpd_req_t *req, char *buf)
{
    memset(ps, 0, sizeof(*ps));
    ps->req = req;
    ps->buf = buf;
    ps->t0_us = esp_timer_get_time();
    ps->low = UINT32_MAX;
    s_ps = ps;
    page_wait_for_memory(true);   /* before the builders ask for their own buffers; before mem_page_busy(), or the
                                   * connection and the page would wait for each other */
    mem_page_busy(true);
}

static esp_err_t page_stream_end(page_stream_t *ps)
{
    page_stream_flush();
    int64_t t_render = esp_timer_get_time();
    if (!ps->failed) httpd_resp_send_chunk(ps->req, NULL, 0);
    int64_t total_ms = (esp_timer_get_time() - ps->t0_us) / 1000;
    if (total_ms > 300) {
        /* A page that takes this long also holds the CPU for that long: say so. */
        ESP_LOGI(TAG, "slow page %s: first data after %lld ms, last chunk handed over after %lld ms, "
                      "finished after %lld ms (%u bytes; %u KB free at the lowest, waited %u ms for memory)", ps->req->uri,
                 (long long)((ps->first_us ? ps->first_us - ps->t0_us : 0) / 1000),
                 (long long)((t_render - ps->t0_us) / 1000), (long long)total_ms, (unsigned)ps->sent,
                 (unsigned)(ps->low / 1024), (unsigned)ps->waited_ms);
    }
    mem_page_busy(false);
    s_ps = NULL;
    return ps->failed ? ESP_FAIL : ESP_OK;
}

static int appendf(char *buf, size_t cap, int off, const char *fmt, ...)
{
    va_list ap;
    if (s_ps && buf == s_ps->buf) {
        size_t room = PAGE_CHUNK - s_ps->len;
        va_start(ap, fmt);
        int n = vsnprintf(s_ps->buf + s_ps->len, room, fmt, ap);
        va_end(ap);
        if (n <= 0) return off;
        if ((size_t)n < room) { s_ps->len += n; return off + n; }
        /* Didn't fit: send what's waiting, then try again in the empty buffer. */
        page_stream_flush();
        va_start(ap, fmt);
        n = vsnprintf(s_ps->buf, PAGE_CHUNK, fmt, ap);
        va_end(ap);
        if ((size_t)n < PAGE_CHUNK) { s_ps->len = n; return off + n; }
        /* One piece bigger than a chunk (a long script): format it on its own. */
        char *tmp = malloc((size_t)n + 1);
        if (tmp) {
            va_start(ap, fmt);
            vsnprintf(tmp, (size_t)n + 1, fmt, ap);
            va_end(ap);
            page_stream_send(tmp, (size_t)n);
            free(tmp);
        } else {
            ESP_LOGE(TAG, "page piece of %d bytes: out of memory", n);
            s_ps->failed = true;
        }
        s_ps->len = 0;
        return off + n;
    }
    va_start(ap, fmt);
    bool room = off >= 0 && (size_t)off < cap;
    int n = vsnprintf(room ? buf + off : NULL, room ? cap - off : 0, fmt, ap);
    va_end(ap);
    return off + (n > 0 ? n : 0);
}

static void fmt_duration(uint32_t secs, char *out, size_t len);

/* httpd_req_recv() returns whatever has arrived so far, which can be only part
 * of a body that came in more than one packet; taking that as the whole form
 * silently dropped the fields at its end. Reads until `len` bytes or the end
 * of the body. Returns the count, or the error if nothing was read. */
static int recv_all(httpd_req_t *req, char *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) return got ? (int)got : r;
        got += (size_t)r;
    }
    return (int)got;
}

/* Reads a small urlencoded form body into out (NUL-terminated). On failure
 * it has already answered the request: return its result from the handler. */
static esp_err_t read_form(httpd_req_t *req, char *out, size_t out_len)
{
    if (req->content_len == 0 || req->content_len >= out_len) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_ERR_INVALID_SIZE;
    }
    int r = recv_all(req, out, req->content_len);
    if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    out[r] = '\0';
    return ESP_OK;
}

/* Handler-side wrapper: read the form or return what read_form() decided. */
#define READ_FORM_OR_RETURN(req, body)                                      \
    do {                                                                    \
        esp_err_t _rf = read_form((req), (body), sizeof(body));             \
        if (_rf != ESP_OK) return _rf == ESP_ERR_INVALID_SIZE ? ESP_OK : ESP_FAIL; \
    } while (0)

/* 303 See Other to loc (the usual answer to a settings form POST). */
static esp_err_t redirect_to(httpd_req_t *req, const char *loc)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static void js_escape(const char *in, char *out, size_t outsz);
static void url_encode_path(const char *in, char *out, size_t outsz);
/* Defined right after html_escape -- forward-declared for the same reason. */
static int append_hint(char *buf, size_t cap, int off, const char *lead, const char *detail);
static int append_setup_password_card(char *buf, size_t cap, int off);
static int append_hw_config_tab(char *buf, size_t cap, int off);
static int append_ha_other_systems_card(char *buf, size_t cap, int off);
static int append_web_password_card(char *buf, size_t cap, int off);
/* Whether the browser that asked for the page being rendered is signed in
 * (or no web password is set). Set by the page handlers before rendering;
 * the web server runs every handler on one task, so a static is safe. Page
 * parts that show secrets check it. */
static bool s_viewer_signed_in = true;
static bool request_signed_in(httpd_req_t *req);
static bool require_signed_in(httpd_req_t *req);
static bool destructive_confirmed(httpd_req_t *req, const char *word);
/* Defined with the Dial Codes & Prompts tab; also used by the answering
 * machine card's default-greeting text. */
static int append_prompt_field(char *buf, size_t cap, int off, const char *clip_name,
                                const char *default_text);
static int append_prompt_field_rows(char *buf, size_t cap, int off, const char *clip_name,
                                     const char *default_text, int rows);

/* firmware/assets/ ships README.md and .gitignore alongside actual clips
 * (see that directory's own README) -- filter those out of "pick a clip to
 * play" lists so a user can't assign a dial code to a non-audio file. */
static bool is_wav_name(const char *name)
{
    size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, ".wav") == 0;
}

/* CONFIG_PLAYER_MP3 clips (see player/Kconfig) -- a real, playable audio
 * asset just like a .wav one, so anywhere is_wav_name() gates "is this a
 * pickable/playable clip, not README.md/.gitignore" needs this alongside
 * it. Kept as a separate helper (not folded into is_wav_name()) because a
 * few call sites -- media_handler's Content-Type, wav_duration_str()'s
 * header parsing -- genuinely need to tell the two formats apart, not just
 * "is it audio". */
static bool is_mp3_name(const char *name)
{
    size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, ".mp3") == 0;
}

/* Best-effort categorization of an ESP_LOG tag/message into the Pi UI's
 * .k.digit / .k.hook / .k.action / .k.debug color classes -- this project's
 * tags don't map 1:1 onto the Pi's original categories, so this is a
 * reasonable approximation, not a faithful port of that logic. */
static const char *log_kind_class(const char *tag, const char *msg)
{
    if (strcmp(tag, "ag1170") == 0) {
        if (strstr(msg, "digit") || strstr(msg, "DIGIT") || strstr(msg, "pulse")) return "digit";
        if (strstr(msg, "hook") || strstr(msg, "SHK") || strstr(msg, "ring")) return "hook";
    }
    if (strcmp(tag, "telephony") == 0 || strcmp(tag, "dialplan") == 0) return "action";
    return "debug";
}

/* Removes ANSI colour escape sequences (ESC '[' ... final-byte) in place.
 * ESP-IDF's log macros wrap every line in colour codes when CONFIG_LOG_COLORS
 * is on; those are meaningless in HTML and render as little boxes, so strip
 * them before the line is parsed/displayed. */
static void strip_ansi(char *s)
{
    char *w = s;
    for (const char *r = s; *r; ) {
        if (*r == 0x1b) {           /* ESC */
            r++;
            if (*r == '[') {
                r++;
                while (*r && !(*r >= '@' && *r <= '~')) r++; /* CSI params */
                if (*r) r++;         /* the final byte (e.g. 'm') */
            }
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/* Parses one "X (12345) tag: rest of message" ESP_LOG line (X = level
 * letter) into .t/.k/.m spans matching the Pi UI's .logline structure.
 * HTML-escaped: log lines carry remote-supplied text (the first line of
 * every SIP packet received, a caller's display name, a paired phone's
 * caller ID), so unescaped they'd let anything on the network inject script
 * into this page. */
static int append_log_line(char *out, size_t out_len, int off, const char *raw)
{
    char line[256];
    strncpy(line, raw, sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    strip_ansi(line); /* drop ESC[...m colour codes before parsing */

    int ms = 0;
    char tag[32] = "";
    const char *msg = line;

    if (line[0] && line[1] == ' ' && line[2] == '(') {
        const char *p = line + 3;
        int n = 0;
        while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; }
        if (*p == ')') {
            p++;
            if (*p == ' ') p++;
            const char *tag_start = p;
            const char *colon = strchr(p, ':');
            if (colon && (size_t)(colon - tag_start) < sizeof(tag)) {
                size_t tlen = colon - tag_start;
                memcpy(tag, tag_start, tlen);
                tag[tlen] = 0;
                msg = colon + 1;
                if (*msg == ' ') msg++;
                ms = n;
            }
        }
    }
    const char *kind = tag[0] ? log_kind_class(tag, msg) : "debug";
    char etag[sizeof(tag) * 6], emsg[sizeof(line) * 6];
    html_escape(tag[0] ? tag : "-", etag, sizeof(etag));
    html_escape(msg, emsg, sizeof(emsg));
    return appendf(out, out_len, off,
        "<div class=\"logline\"><span class=\"t\">%d</span>"
        "<span class=\"k %s\">%s</span><span class=\"m\">%s</span></div>",
        ms, kind, etag, emsg);
}

/* Renders the whole logbuf snapshot as a .logpanel, newest line first (like
 * the Pi UI) so you don't have to scroll after every 5s auto-refresh --
 * logbuf_snapshot() itself returns oldest-first, so the line pointers are
 * collected up front and walked in reverse. Returns the new offset. */
static int append_log_panel(char *out, size_t out_len, int off, char *log_snapshot)
{
    off = appendf(out, out_len, off,
        "<div class=\"logpanel\" style=\"margin-top:16px\"><h2>Recent log"
        "<button type=\"button\" onclick=\"copyLog(this)\">Copy log</button>"
        "</h2><div class=\"logbody\" data-notr>");

    size_t max_lines = 600;
    char **lines = malloc(max_lines * sizeof(char *));
    size_t nlines = 0;
    if (lines) {
        char *saveptr = NULL;
        char *line = strtok_r(log_snapshot, "\n", &saveptr);
        while (line && nlines < max_lines) {
            if (*line) lines[nlines++] = line;
            line = strtok_r(NULL, "\n", &saveptr);
        }
        for (size_t i = nlines; i > 0; i--) {
            off = append_log_line(out, out_len, off, lines[i - 1]);
        }
        free(lines);
    }

    /* Plain execCommand fallback first because this page is normally loaded
     * over http://<name>.local, which most browsers don't treat as a secure
     * context -- navigator.clipboard is unavailable there, only on https or
     * localhost. */
    off = appendf(out, out_len, off, "</div></div>"
        "<script>function copyLog(btn){"
        "var text=btn.closest('.logpanel').querySelector('.logbody').innerText;"
        "function fallback(){"
        "var ta=document.createElement('textarea');ta.value=text;"
        "ta.style.position='fixed';ta.style.opacity='0';"
        "document.body.appendChild(ta);ta.focus();ta.select();"
        "try{document.execCommand('copy');}catch(e){}"
        "document.body.removeChild(ta);}"
        "if(navigator.clipboard&&navigator.clipboard.writeText){"
        "navigator.clipboard.writeText(text).catch(fallback);"
        "}else{fallback();}"
        "var t=btn.textContent;btn.textContent='Copied!';"
        "setTimeout(function(){btn.textContent=t;},1500);}"
        "</script>");
    return off;
}

/* Renders the activity ring buffer (activity.h's structured "what just
 * happened" log -- calls, recordings, dial errors...) as a panel visually
 * consistent with append_log_panel() above (same .logpanel/.logbody/.logline
 * classes), but simpler: no ANSI-stripping or tag/kind parsing needed since
 * activity_get() already returns clean, pre-formatted, relative-time-
 * prefixed strings, newest first. HTML-escaped per line (unlike log lines,
 * which are entirely our own ESP_LOG text): some entries embed remote-
 * supplied text (inbound caller name/number, see telephony.c's
 * on_voip_incoming()), so this can't skip escaping the way append_log_line()
 * does. */
static int append_activity_panel(char *buf, size_t cap, int off)
{
    char lines[20][96];
    size_t n = activity_get(lines, 20);

    off = appendf(buf, cap, off,
        "<div class=\"logpanel\" style=\"margin-top:16px\"><h2>Recent activity</h2>"
        "<div class=\"logbody\">");
    if (n == 0) {
        off = appendf(buf, cap, off,
            "<div class=\"empty\">nothing yet</div>");
    } else {
        for (size_t i = 0; i < n && (size_t)off < cap; i++) {
            char eline[96 * 6];
            html_escape(lines[i], eline, sizeof(eline));
            off = appendf(buf, cap, off,
                "<div class=\"logline\"><span class=\"m\">%s</span></div>", eline);
        }
    }
    off = appendf(buf, cap, off, "</div></div>");
    return off;
}

/* A JSON answer written straight into one growing buffer. /api/status is asked for every second or two by every open
 * page: as a cJSON tree it was some 250 small allocations, about 14 KB for a 2.2 KB answer. */
typedef struct { char *b; size_t len, cap; bool first, oom; } jw_t;

static void jw_raw(jw_t *j, const char *t, size_t n)
{
    if (j->oom) return;
    if (j->len + n + 1 > j->cap) {
        size_t cap = j->len + n + 1 + 1024;
        char *b = realloc(j->b, cap);
        if (!b) { j->oom = true; return; }
        j->b = b;
        j->cap = cap;
    }
    memcpy(j->b + j->len, t, n);
    j->len += n;
    j->b[j->len] = '\0';
}

static void jw_text(jw_t *j, const char *t)
{
    jw_raw(j, "\"", 1);
    for (const char *c = t ? t : ""; *c; c++) {
        char e[8];
        if (*c == '"' || *c == '\\') { e[0] = '\\'; e[1] = *c; jw_raw(j, e, 2); }
        else if ((unsigned char)*c < 0x20) jw_raw(j, e, (size_t)snprintf(e, sizeof(e), "\\u%04x", (unsigned char)*c));
        else jw_raw(j, c, 1);
    }
    jw_raw(j, "\"", 1);
}

/* The comma and "key": in front of a value; key NULL = an array's item. */
static void jw_key(jw_t *j, const char *key)
{
    if (!j->first) jw_raw(j, ",", 1);
    j->first = false;
    if (key) { jw_text(j, key); jw_raw(j, ":", 1); }
}

static void jw_open(jw_t *j, const char *key, char c) { jw_key(j, key); jw_raw(j, &c, 1); j->first = true; }
static void jw_close(jw_t *j, char c) { jw_raw(j, &c, 1); j->first = false; }
static void jw_str(jw_t *j, const char *key, const char *v) { jw_key(j, key); jw_text(j, v); }
static void jw_bool(jw_t *j, const char *key, bool v) { jw_key(j, key); jw_raw(j, v ? "true" : "false", v ? 4 : 5); }
static void jw_num(jw_t *j, const char *key, double v)
{
    char t[32];
    int n = v == (double)(int64_t)v ? snprintf(t, sizeof(t), "%lld", (long long)v) : snprintf(t, sizeof(t), "%.3f", v);
    jw_key(j, key);
    jw_raw(j, t, (size_t)n);
}

/* The answer, for the caller to free; NULL when out of memory. */
static char *build_status_json(void)
{
    jw_t w = { .first = true }, *j = &w;
    jw_open(j, NULL, '{');
    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    int num_lines = board_hw_config_get().num_lines;

    /* Board identity up top so a script polling every board's /api/status can
     * tell them apart (name), group by hardware, or key on the serial. */
    char name[40], hw[64], serial[16];
    wifi_live_name(name, sizeof(name));
    board_hardware_str(hw, sizeof(hw));
    board_serial_str(serial, sizeof(serial));
    jw_str(j, "board_name", name);
    jw_str(j, "hardware", hw);
    jw_str(j, "serial", serial);
    jw_str(j, "fw_version", esp_app_get_description()->version);
    jw_str(j, "board_image", BOARD_IMAGE_ID); /* "smd4/16MB": which firmware file fits this board */

    jw_bool(j, "wifi_connected", wifi_is_connected());
    jw_str(j, "net_link", net_link_name());   /* "eth", "wifi" or "" */
    jw_str(j, "wifi_ssid", wifi_get_ssid());
    jw_str(j, "wifi_ip", ip);
    jw_num(j, "wifi_rssi", wifi_rssi());
    jw_num(j, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    jw_num(j, "reset_reason", (double)esp_reset_reason()); /* esp_reset_reason_t */
    {
        board_restart_stats_t rs;
        board_restart_stats_get(&rs);
        jw_num(j, "restarts_brownout", (double)rs.brownouts);
        jw_num(j, "codec_repairs", es8388_repairs());
        jw_bool(j, "power_warning", rs.power_warning);
        jw_bool(j, "jitter_buffer_suggested", rtp_jitter_buffer_suggested());
    }
    jw_num(j, "heap_free", (double)esp_get_free_heap_size());
    jw_num(j, "heap_min_free", (double)esp_get_minimum_free_heap_size());
    jw_num(j, "heap_largest_block",
                            (double)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    jw_bool(j, "memory_low", webui_memory_low());
    jw_num(j, "storage_used", (double)storage_used_bytes());
    jw_num(j, "storage_write_kbs", (double)(int)storage_write_kbs());   /* 0 = no big write yet */
    jw_bool(j, "storage_slow", storage_writes_slow());
    jw_num(j, "storage_cap", (double)storage_cap_bytes());
    jw_bool(j, "storage_on_sd", storage_using_sd());

    /* Diagnostics / DVT-harness introspection. */
    jw_str(j, "log_level", logctl_level_name(logctl_get_level()));
    jw_bool(j, "test_mode", telephony_test_enabled());
    jw_bool(j, "test_loopback", audio_test_loopback());
    /* No passwords here -- server/user only, so a test harness can snapshot
     * the persisted VoIP config before poking it and restore it after. */
    jw_str(j, "voip_server", voip_server());
    jw_str(j, "voip_prov_hello", voip_prov_hello_status());
    jw_bool(j, "voip_server_found", voip_server_found());
    jw_str(j, "voip_user0", voip_user(0));
    if (num_lines > 1) {
        jw_str(j, "voip_user1", voip_user(1));
    }

    bt_companion_status_t bt_st = bt_companion_get_status();
    jw_bool(j, "bt_enabled", bt_st.enabled);
    jw_bool(j, "bt_link_up", bt_st.link_up);
    jw_bool(j, "bt_connected", bt_st.bt_connected);
    jw_bool(j, "bt_asleep", bt_st.asleep);
    jw_str(j, "bt_paired_name", bt_st.paired_name);
    jw_str(j, "bt_addr", bt_st.bd_addr);
    {
        bt_companion_detect_t d = bt_companion_detect_result();
        jw_str(j, "bt_detected",
                                !d.ran ? "unchecked" : d.found == BOARD_BT_BM64 ? "bm64"
                                : d.found == BOARD_BT_BT401 ? "bt401" : "none");
        jw_bool(j, "bt_module_autoset", d.changed);
    }
    {
        board_bt_module_t m = bt_companion_module();
        jw_str(j, "bt_module",
                                m == BOARD_BT_BM64 ? "bm64" : m == BOARD_BT_BT401 ? "bt401" : "none");
    }

    {
        char wh[WEBHOOK_URL_MAX];
        webhook_url_get(wh, sizeof(wh));
        jw_bool(j, "webhook_on", wh[0] != '\0');
        jw_num(j, "webhook_last_status", webhook_last_status());
        mqtt_ha_state_t ms = mqtt_ha_state();
        jw_str(j, "mqtt",
                                ms == MQTT_HA_CONNECTED ? "connected" : ms == MQTT_HA_CONNECTING ? "connecting" : "off");
        jw_num(j, "mqtt_heap_cost", mqtt_ha_heap_cost());
        jw_num(j, "new_messages", telephony_new_messages());
        {
            static const char *const cs[] = { "idle", "armed", "recording", "saving" };
            jw_str(j, "callcap", cs[callcap_state() & 3]);
            jw_str(j, "callcap_last", callcap_last_name());
        }
    }

    {
        /* Is the audio engine keeping up? Counts since boot; work_max_us is
         * since the last read (this one resets it). See audio_timing(). */
        audio_timing_t at;
        audio_timing(&at);
        jw_open(j, "audio", '{');
        jw_num(j, "earpiece_lost_ms", at.earpiece_lost_ms);
        jw_num(j, "mic_lost_ms", at.mic_lost_ms);
        jw_num(j, "uncancelled_ms", at.uncancelled_ms);
        jw_num(j, "work_max_us", at.work_max_us);
        jw_close(j, '}');
    }
    jw_open(j, "lines", '[');
    for (int l = 0; l < num_lines; l++) {
        jw_open(j, NULL, '{');
        jw_num(j, "line", l);
        jw_str(j, "state", telephony_state_name(telephony_state(l)));
        jw_str(j, "last_number", telephony_last_number(l));
        /* No escaping here (unlike the HTML page): jw_text() does the JSON
         * quoting, and consumers of this API get the raw value. */
        jw_str(j, "caller_name", telephony_caller_name(l));
        jw_str(j, "caller_number", telephony_caller_number(l));
        jw_num(j, "rx_level", audio_rx_level(l));
        {
            rtp_stats_t rs;
            rtp_stats_get(l, &rs);
            jw_open(j, "rtp", '{');
            jw_bool(j, "active", rs.active);
            jw_num(j, "duration_s", rs.duration_s);
            jw_num(j, "rx_pkts", rs.rx_pkts);
            jw_num(j, "rx_lost", rs.rx_lost);
            jw_num(j, "rx_late", rs.rx_late);
            jw_num(j, "rx_gaps60", rs.rx_gaps60);
            jw_num(j, "rx_max_gap_ms", rs.rx_max_gap_ms);
            jw_num(j, "jitter_ms", rs.jitter_us / 1000.0);
            jw_num(j, "dl_drops", rs.dl_drops);
            jw_num(j, "playout_delay_ms", rs.jb_delay_ms);
            jw_num(j, "playout_max_delay_ms", rs.jb_max_delay_ms);
            jw_num(j, "concealed_ms", rs.concealed_ms);
            jw_num(j, "playout_dropped", rs.jb_dropped);
            jw_num(j, "too_late", rs.too_late);
            jw_num(j, "tx_pkts", rs.tx_pkts);
            jw_num(j, "tx_underruns", rs.tx_underruns);
            jw_num(j, "tx_send_fail", rs.tx_send_fail);
            jw_num(j, "rssi_start", rs.rssi_start);
            jw_num(j, "rssi_end", rs.rssi_end);
            jw_bool(j, "jb_on", rs.jb_on);
            jw_close(j, '}');
        }
        if (aec_is_enabled(l)) {
            /* Stats since the last read (reading resets them). */
            aec_status_t as;
            aec_get_status(l, &as);
            jw_open(j, "aec", '{');
            jw_num(j, "delay_ms", as.delay_ms);
            jw_num(j, "erle_db", as.erle_db);
            jw_num(j, "freeze_pct", as.freeze_pct);
            jw_bool(j, "converged", as.converged);
            jw_num(j, "avg_us", as.avg_us);
            jw_num(j, "max_us", as.max_us);
            jw_close(j, '}');
        }
        jw_close(j, '}');
    }
    jw_close(j, ']');
    jw_close(j, '}');
    if (w.oom) { free(w.b); return NULL; }
    return w.b;
}

static esp_err_t status_json_handler(httpd_req_t *req)
{
    /* During the board's own update download, one status every 10 s at most. */
    if (autoupdate_downloading(NULL, 0, NULL)) {
        static int64_t last_us;
        int64_t now = esp_timer_get_time();
        if (last_us && now - last_us < 10LL * 1000000) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_set_hdr(req, "Retry-After", "10");
            return httpd_resp_sendstr(req, "updating");
        }
        last_us = now;
    }
    char *text = build_status_json();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "{}");
    free(text);
    return ESP_OK;
}

/* GET /api/tasks: every task's least free stack since boot, plus heap
 * figures, for sizing stacks from measurements rather than guesses. */
static esp_err_t tasks_json_handler(httpd_req_t *req)
{
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = malloc(n * sizeof(*ts));
    if (!ts) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    n = uxTaskGetSystemState(ts, n, NULL);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "heap_free", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "heap_min_free", (double)esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(root, "heap_largest_block",
                            (double)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    /* The lowest free RAM of each hour, newest first, for a look back over a night. */
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
    cJSON *lows = cJSON_AddArrayToObject(root, "heap_lows");
    for (int i = 0; i < HEAP_LOW_HOURS; i++) {
        heap_low_t l;
        if (!logbuf_heap_low(i, &l)) continue;
        cJSON *j = cJSON_CreateObject();
        cJSON_AddNumberToObject(j, "ago_s", (double)(up - l.uptime_s));
        cJSON_AddNumberToObject(j, "free", l.free);
        cJSON_AddNumberToObject(j, "largest_block", l.largest_block);
        cJSON_AddStringToObject(j, "after", l.after);
        cJSON_AddItemToArray(lows, j);
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "tasks");
    for (UBaseType_t i = 0; i < n; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", ts[i].pcTaskName);
        cJSON_AddNumberToObject(t, "prio", ts[i].uxCurrentPriority);
        /* bytes on this port (StackType_t is uint8_t) */
        cJSON_AddNumberToObject(t, "stack_free_min", ts[i].usStackHighWaterMark);
        cJSON_AddItemToArray(arr, t);
    }
    free(ts);
    char *text = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "{}");
    cJSON_Delete(root);
    free(text);
    return ESP_OK;
}

extern const uint8_t style_css_start[] asm("_binary_style_css_start");
extern const uint8_t style_css_end[]   asm("_binary_style_css_end");

/* The stylesheet and tab icons carry an ETag naming this firmware build, and
 * "no-cache": the browser keeps its copy and asks each time whether it changed,
 * and the answer is a bodiless 304 instead of the file (style.css is 36 KB, and
 * used to be sent with every page, through the same network buffers a call needs).
 * A new build has a new tag, so an update is never stuck with an old stylesheet. */
static const char *build_etag(void)
{
    static char tag[24];
    if (!tag[0]) {
        char sha[17];
        esp_app_get_elf_sha256(sha, sizeof(sha));
        snprintf(tag, sizeof(tag), "\"%s\"", sha);
    }
    return tag;
}

/* True (and the 304 sent) if the browser's copy is this build's. */
static bool send_not_modified(httpd_req_t *req)
{
    char inm[40];
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", build_etag());
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK &&
        strcmp(inm, build_etag()) == 0) {
        httpd_resp_set_status(req, "304 Not Modified");
        httpd_resp_send(req, NULL, 0);
        return true;
    }
    return false;
}

extern const uint8_t tr_js_start[] asm("_binary_tr_js_start");
extern const uint8_t tr_js_end[]   asm("_binary_tr_js_end");

/* GET /static/tr.js -- the script that translates a page in the browser (see tr.js). */
static esp_err_t static_trjs_handler(httpd_req_t *req)
{
    if (send_not_modified(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/javascript");
    httpd_resp_send(req, (const char *)tr_js_start, tr_js_end - tr_js_start - 1);   /* TXTFILES add a NUL */
    return ESP_OK;
}

/* GET /static/lang.json -- the current language's dictionary for tr.js: the file i18n_<lang>.json
 * from storage, streamed in small pieces (it is 50-250 KB; the board never holds it in memory). A
 * gzipped file is sent as it is, marked as such. The ETag is the file's size and checksum, worked
 * out once per change to storage, so a browser fetches the file again only when it changed. */
static esp_err_t lang_json_handler(httpd_req_t *req)
{
    char lang[8], name[24];
    board_language_get(lang, sizeof(lang));
    storage_reader_t rd;
    snprintf(name, sizeof(name), "i18n_%s.json", lang);
    if (strcmp(lang, "en") == 0 || storage_read_open(name, &rd) != ESP_OK) {
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no translation on this board");
        return ESP_OK;
    }
    char *chunk = malloc(2048);
    if (!chunk) { storage_read_close(&rd); httpd_resp_send_500(req); return ESP_FAIL; }

    static uint32_t tag_gen = UINT32_MAX, tag_crc;
    static size_t tag_size;
    static char tag_lang[8];
    static bool tag_gz;
    if (tag_gen != storage_generation() || strcmp(tag_lang, lang) != 0) {
        uint32_t crc = 0;
        size_t n, total = 0;
        bool gz = false;
        while ((n = storage_read_chunk(&rd, chunk, 2048)) > 0) {
            if (total == 0) gz = n >= 2 && (uint8_t)chunk[0] == 0x1f && (uint8_t)chunk[1] == 0x8b;
            crc = esp_rom_crc32_le(crc, (const uint8_t *)chunk, n);
            total += n;
            g_webui_progress++;
        }
        tag_gen = storage_generation(); tag_crc = crc; tag_size = total; tag_gz = gz;
        snprintf(tag_lang, sizeof(tag_lang), "%s", lang);
        storage_read_seek(&rd, 0);
    }
    char etag[40], inm[48];
    snprintf(etag, sizeof(etag), "\"%s-%u-%08x\"", lang, (unsigned)tag_size, (unsigned)tag_crc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", etag);
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK && strcmp(inm, etag) == 0) {
        free(chunk);
        storage_read_close(&rd);
        httpd_resp_set_status(req, "304 Not Modified");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (tag_gz) httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    size_t n;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && (n = storage_read_chunk(&rd, chunk, 2048)) > 0) {
        err = httpd_resp_send_chunk(req, chunk, n);
        g_webui_progress++;
    }
    free(chunk);
    storage_read_close(&rd);
    if (err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

static esp_err_t static_css_handler(httpd_req_t *req)
{
    if (send_not_modified(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/css");
    httpd_resp_send(req, (const char *)style_css_start,
                     style_css_end - style_css_start);
    return ESP_OK;
}

extern const uint8_t favicon_svg_start[] asm("_binary_favicon_svg_start");
extern const uint8_t favicon_svg_end[]   asm("_binary_favicon_svg_end");
extern const uint8_t favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[]   asm("_binary_favicon_ico_end");
extern const uint8_t favicon_blue_svg_start[] asm("_binary_favicon_blue_svg_start");
extern const uint8_t favicon_blue_svg_end[]   asm("_binary_favicon_blue_svg_end");
extern const uint8_t favicon_blue_ico_start[] asm("_binary_favicon_blue_ico_start");
extern const uint8_t favicon_blue_ico_end[]   asm("_binary_favicon_blue_ico_end");

/* The tab icon is always the olive dial for now (the blue one and the saved
 * Settings choice are kept in the tree but not offered). */
static bool icon_is_blue(void)
{
    return false;
}

/* GET /static/favicon.svg -- what append_page_head()'s <link rel="icon"
 * type="image/svg+xml"> points at. Scalable, and what Chrome/Firefox
 * actually use. */
static esp_err_t favicon_svg_handler(httpd_req_t *req)
{
    if (send_not_modified(req)) return ESP_OK;
    bool blue = icon_is_blue();
    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_send(req, (const char *)(blue ? favicon_blue_svg_start : favicon_svg_start),
                     blue ? favicon_blue_svg_end - favicon_blue_svg_start : favicon_svg_end - favicon_svg_start);
    return ESP_OK;
}

/* GET /favicon.ico -- a real PNG-in-ICO raster fallback (see
 * firmware/bringup/gen_favicon.py), not the SVG re-served under an .ico
 * name. An earlier version did serve the SVG here on the theory that
 * browsers key off Content-Type, not the URL extension -- true for
 * Chrome/Firefox, but Safari's own-initiative /favicon.ico probe (which
 * runs regardless of the page's <link rel="icon"> tags) has never reliably
 * rendered SVG there, which is why the tab icon wasn't showing up in
 * Safari. This path and the <link rel="icon" href="/favicon.ico"> tag in
 * append_page_head() now both point at real raster data instead. */
static esp_err_t favicon_ico_handler(httpd_req_t *req)
{
    if (send_not_modified(req)) return ESP_OK;
    bool blue = icon_is_blue();
    httpd_resp_set_type(req, "image/x-icon");
    httpd_resp_send(req, (const char *)(blue ? favicon_blue_ico_start : favicon_ico_start),
                     blue ? favicon_blue_ico_end - favicon_blue_ico_start : favicon_ico_end - favicon_ico_start);
    return ESP_OK;
}

/* Escape text that came from off-device into HTML body text. Needed for
 * caller ID specifically: the display name and number are copied verbatim
 * out of a remote UA's SIP From header, so they're attacker-controlled
 * strings being rendered into this page -- everything else the status page
 * prints originates on this device. Truncates rather than overflowing;
 * always NUL-terminates. */
/* Percent-encodes a file name for use in a URL path: everything except
 * RFC 3986 unreserved characters. Pairs with media_name_from_uri(). */
static void url_encode_path(const char *in, char *out, size_t outsz)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    if (outsz == 0) return;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        bool plain = isalnum(*p) || *p == '-' || *p == '.' || *p == '_' || *p == '~';
        if (plain) {
            if (o + 1 >= outsz) break;
            out[o++] = (char)*p;
        } else {
            if (o + 3 >= outsz) break;
            out[o++] = '%';
            out[o++] = hx[*p >> 4];
            out[o++] = hx[*p & 0xF];
        }
    }
    out[o] = '\0';
}

static void html_escape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    if (outsz == 0) return;
    for (size_t i = 0; in[i] && o < outsz - 1; i++) {
        const char *rep = NULL;
        switch (in[i]) {
            case '<':  rep = "&lt;";   break;
            case '>':  rep = "&gt;";   break;
            case '&':  rep = "&amp;";  break;
            case '"':  rep = "&quot;"; break;
            case '\'': rep = "&#39;";  break;
            default: break;
        }
        if (rep) {
            size_t rl = strlen(rep);
            if (o + rl >= outsz) break; /* no room for the whole entity */
            memcpy(out + o, rep, rl);
            o += rl;
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = '\0';
}

/* The same fold for a hint that is already inside <p class="hint">...</p>
 * (most are, as one %s): write "Lead." HINT_FOLD "The rest." HINT_FOLD_END.
 * It closes that paragraph after the lead, puts the rest in the folded part,
 * and leaves an empty hidden paragraph for the caller's own </p> to close. */
#define HINT_FOLD     "</p><details class=\"hint-detail\"><summary></summary><p class=\"hint\">"
#define HINT_FOLD_END "</p></details><p class=\"hint\" hidden>"

/* A card's explanatory text as a short always-visible lead line plus a
 * collapsed <details> for the rest, instead of one long <p class="hint">
 * paragraph -- the fine print was hard to read and cluttered the page
 * (see style.css's .hint-lead/.hint-detail). `detail` empty/NULL just
 * renders `lead` as a plain hint, so an already-short hint doesn't get a
 * pointless "more detail" toggle with nothing behind it. Both arguments
 * are trusted static English text (i18n_str() defaults or literals), not
 * escaped -- same assumption every other hint in this file already makes. */
static int append_hint(char *buf, size_t cap, int off, const char *lead, const char *detail)
{
    if (!detail || !detail[0]) {
        return appendf(buf, cap, off,
            "<p class=\"hint\">%s</p>", lead);
    }
    return appendf(buf, cap, off,
        "<p class=\"hint-lead\">%s</p>"
        "<details class=\"hint-detail\"><summary></summary><p class=\"hint\">%s</p></details>",
        lead, detail);
}

/* Escapes for a single-quoted JS string literal embedded directly in an
 * inline <script> block (see append_bluetooth_tab()'s live-status JS) --
 * i18n_str() strings are translator-supplied at runtime, not just the
 * hardcoded English defaults, so a translated string containing an
 * apostrophe or backslash has to be escaped here rather than assumed safe. */
static void js_escape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    if (outsz == 0) return;
    for (size_t i = 0; in[i] && o < outsz - 1; i++) {
        if ((in[i] == '\'' || in[i] == '\\') && o + 2 < outsz) {
            out[o++] = '\\';
            out[o++] = in[i];
        } else if (in[i] == '\n' || in[i] == '\r') {
            continue; /* strip -- these are short single-line UI strings */
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = '\0';
}

/* Every page handler here builds its response into one malloc(cap) buffer
 * via repeated `off += snprintf(buf + off, ((size_t)off < cap) ? cap - off
 * : 0, ...)` calls, then calls httpd_resp_send(req, buf, <length>) once at
 * the end. snprintf's return value is the length that WOULD have been
 * written, which keeps growing past `cap` once truncation starts (each
 * further guarded call passes size 0 and writes nothing, but still returns
 * its own would-be length) -- so a too-small `cap` estimate means `off`
 * ends up bigger than the buffer actually is. Passing that raw `off`
 * straight to httpd_resp_send() tells it to read past the end of a
 * malloc'd buffer -- adjacent heap memory ends up in the HTTP response.
 * Route every such call through this instead of a raw `off`. */
static size_t clamp_send_len(int off, size_t cap)
{
    if (off <= 0) return 0;
    size_t len = (size_t)off;
    if (len >= cap) {
        /* The page was cut off -- whatever came last (often a <script>) is
         * missing. Not visible in the browser, so say so here: this is how
         * the setup page's network list silently broke (2026-10-02). */
        ESP_LOGE(TAG, "page truncated: needed %u bytes, buffer %u -- raise its room",
                 (unsigned)len + 1, (unsigned)cap);
    }
    return (len < cap) ? len : (cap ? cap - 1 : 0);
}

/* Same green/gray/amber "pill" classes the Pi UI uses for line state. */
static const char *pill_class_for(tel_state_t s)
{
    switch (s) {
    case TEL_IDLE: return "off";
    case TEL_BUSY:
    case TEL_REORDER:
    case TEL_RECORDING: return "busy";
    default: return "on"; /* dialtone/dialing/ringback/ringing/incall/playing */
    }
}

/* Status / Recordings / Settings. The Dial Guide used to be its own 4th tab
 * (see pi_rotary_phone/web/templates/index.html for the Pi UI this mirrored)
 * -- its cards are now merged onto the Status page itself
 * (append_dialguide_cards()), so there's no separate tab for it any more;
 * /guide still resolves, just as a redirect to /. Shared across every page
 * handler so the tab set and .active highlighting can't drift out of sync
 * between pages. */
typedef struct { const char *href; const char *label; const char *i18n_key; } nav_tab_t;
static const nav_tab_t NAV_TABS[] = {
    { "/",           "Status",     "nav.status" },
    { "/recordings", "Recordings", "nav.recordings" },
    { "/settings",   "Settings",   "nav.settings" },
};
#define NAV_TABS_N (sizeof(NAV_TABS) / sizeof(NAV_TABS[0]))

/* Languages with a real regional tone treatment today (tones/tone_regions.h
 * -- kept as a small, separate list here rather than exposing that
 * component's private table, since this is purely a display concern: name +
 * flag emoji for the header picker below). Deliberately short -- see
 * i18n_str()'s doc comment (i18n.h) for why this project isn't bundling a
 * long language list into firmware. Adding a region to tone_regions.h and
 * forgetting to add it here just means that language doesn't show in the
 * picker yet (safe, obvious gap) -- board_language_set() itself still
 * accepts any code via the console/API either way. */
/* ready: the project has a translation for it (firmware/assets/i18n/<code>.json), so the menus offer it.
 * The others show once their file is on the board (upload_i18n.py), which is how a translator starts one. */
typedef struct { const char *code; const char *flag; const char *name; bool ready; } ui_lang_t;
static const ui_lang_t UI_LANGUAGES[] = {
    { "en", "\xf0\x9f\x87\xba\xf0\x9f\x87\xb8", "English", true },
    { "it", "\xf0\x9f\x87\xae\xf0\x9f\x87\xb9", "Italiano", true },
    { "de", "\xf0\x9f\x87\xa9\xf0\x9f\x87\xaa", "Deutsch", false },
    { "fr", "\xf0\x9f\x87\xab\xf0\x9f\x87\xb7", "Fran\xc3\xa7""ais", true },
    { "es", "\xf0\x9f\x87\xaa\xf0\x9f\x87\xb8", "Espa\xc3\xb1ol", false },
};
#define UI_LANGUAGES_N (sizeof(UI_LANGUAGES) / sizeof(UI_LANGUAGES[0]))

/* A language only does anything once its string table is on this board
 * (i18n_<code>.json in storage -- see i18n.h; upload_i18n.py puts it
 * there). English is built in. */
static bool ui_language_available(const char *code)
{
    if (strcmp(code, "en") == 0) return true;
    /* Every page's language picker asks about every language, and looking up
     * a file that isn't there takes ~225 ms on this flash filesystem: four
     * absent translations made every page a second slower to start, and the
     * web server held the CPU that whole time. The answer only changes when
     * a file does, so it's remembered until then. */
    static uint32_t gen = UINT32_MAX;
    static bool known[UI_LANGUAGES_N];
    if (gen != storage_generation()) {
        gen = storage_generation();
        for (size_t i = 0; i < UI_LANGUAGES_N; i++) {
            char name[24];
            snprintf(name, sizeof(name), "i18n_%s.json", UI_LANGUAGES[i].code);
            uint8_t probe;
            size_t got;
            known[i] = strcmp(UI_LANGUAGES[i].code, "en") == 0 ||
                       storage_read(name, &probe, sizeof(probe), &got) == ESP_OK;
        }
    }
    for (size_t i = 0; i < UI_LANGUAGES_N; i++) {
        if (strcmp(UI_LANGUAGES[i].code, code) == 0) return known[i];
    }
    return false;
}

/* <option>s for a language picker. Languages with no string table on this
 * board are shown but disabled (greyed out), so it's clear they exist but
 * would change nothing -- except the one currently selected, which stays
 * enabled so the form still submits a valid value. */
/* The language the spoken messages are in: the voice pack's, or English with none installed. */
static const char *voice_pack_lang(void)
{
    static char lang[4];
    weather_status_t st = weather_status();
    snprintf(lang, sizeof(lang), "%s", st.pack == WEATHER_PACK_READY && st.pack_lang[0] ? st.pack_lang : "en");
    return lang;
}

/* can_get: the page can fetch a language that isn't on the board yet (the header menu: it goes to
 * Settings -> General -> Language, which downloads it). The Wi-Fi setup page can't: no internet there. */
static int append_language_options(char *out, size_t cap, int off, const char *cur, bool can_get)
{
    for (size_t i = 0; i < UI_LANGUAGES_N; i++) {
        bool selected = strcmp(UI_LANGUAGES[i].code, cur) == 0;
        bool available = ui_language_available(UI_LANGUAGES[i].code);
        if (!UI_LANGUAGES[i].ready && !available && !selected) continue;   /* nothing to download for it yet */
        off = appendf(out, cap, off,
            "<option value=\"%s\"%s%s>%s %s%s</option>",
            UI_LANGUAGES[i].code, selected ? " selected" : "",
            available || selected ? "" : can_get ? " data-get=\"1\"" : " disabled",
            UI_LANGUAGES[i].flag, UI_LANGUAGES[i].name,
            available ? "" : can_get ? " \xe2\x80\x94 download" : " \xe2\x80\x94 not on this board yet");
    }
    return off;
}

/* Curated POSIX TZ strings for the Quiet Hours card's timezone dropdown --
 * same "short, deliberately incomplete" philosophy as UI_LANGUAGES above:
 * board_timezone_set() (and the still-live /timezone_set endpoint) accept
 * any POSIX TZ string via the console/API either way, so a zone missing
 * here is a UI gap, not a functional one. "" means UTC (board_timezone_get()'s
 * own convention -- see its callers). Look a zone's string up at
 * github.com/nayarsystems/posix_tz_db if adding one. */
/* `iana` lists the IANA zone names a browser is likely to report for this
 * entry, so the page can offer to set the board to whatever zone the person
 * viewing it is actually in (see TZ_DETECT_JS). Not exhaustive -- an
 * unmatched zone just means no offer, and the dropdown still works. */
typedef struct { const char *tz; const char *label; const char *iana; } ui_tz_t;
static const ui_tz_t UI_TIMEZONES[] = {
    { "", "UTC", "UTC,Etc/UTC,Etc/GMT" },
    { "HST10", "Hawaii (no DST)", "Pacific/Honolulu" },
    { "AKST9AKDT,M3.2.0,M11.1.0", "US Alaska", "America/Anchorage,America/Juneau,America/Nome" },
    { "PST8PDT,M3.2.0,M11.1.0", "US Pacific",
      "America/Los_Angeles,America/Vancouver,America/Tijuana" },
    { "MST7", "US Arizona (no DST)", "America/Phoenix" },
    { "MST7MDT,M3.2.0,M11.1.0", "US Mountain", "America/Denver,America/Edmonton,America/Boise" },
    { "CST6CDT,M3.2.0,M11.1.0", "US Central",
      "America/Chicago,America/Winnipeg,America/Mexico_City" },
    { "EST5EDT,M3.2.0,M11.1.0", "US Eastern",
      "America/New_York,America/Toronto,America/Detroit,America/Montreal" },
    { "GMT0BST,M3.5.0/1,M10.5.0", "UK / Ireland", "Europe/London,Europe/Dublin,Europe/Lisbon" },
    { "CET-1CEST,M3.5.0,M10.5.0/3", "Central Europe",
      "Europe/Paris,Europe/Berlin,Europe/Madrid,Europe/Rome,Europe/Amsterdam,"
      "Europe/Brussels,Europe/Vienna,Europe/Stockholm,Europe/Oslo,Europe/Copenhagen,"
      "Europe/Zurich,Europe/Prague,Europe/Warsaw,Europe/Budapest" },
    { "EET-2EEST,M3.5.0/3,M10.5.0/4", "Eastern Europe",
      "Europe/Athens,Europe/Helsinki,Europe/Bucharest,Europe/Kyiv,Europe/Kiev,Europe/Riga,"
      "Europe/Vilnius,Europe/Tallinn,Europe/Sofia" },
    { "IST-5:30", "India (no DST)", "Asia/Kolkata,Asia/Calcutta,Asia/Colombo" },
    { "CST-8", "China (no DST)",
      "Asia/Shanghai,Asia/Hong_Kong,Asia/Macau,Asia/Taipei,Asia/Singapore" },
    { "JST-9", "Japan (no DST)", "Asia/Tokyo,Asia/Seoul" },
    { "AEST-10AEDT,M10.1.0,M4.1.0/3", "Australia Eastern",
      "Australia/Sydney,Australia/Melbourne,Australia/Canberra,Australia/Hobart" },
};
#define UI_TIMEZONES_N (sizeof(UI_TIMEZONES) / sizeof(UI_TIMEZONES[0]))

/* Light/dark theme: style.css follows the device (prefers-color-scheme) unless
 * <html data-theme> says otherwise. This runs in <head>, before the page
 * draws, so a saved choice never flashes the other theme first; the header
 * button cycles Auto -> Light -> Dark. */
/* The "Update automatically" box a self-refreshing card carries (see arLiveBox in THEME_JS). */
#define LIVE_BOX(key, label) \
    "<label class=\"livechk\"><input type=\"checkbox\" id=\"live-" key "\"> " label "</label>"

static const char THEME_JS[] =
    "<script>"
    "try{var t=localStorage.getItem('rd-theme');"
    "if(t)document.documentElement.setAttribute('data-theme',t);}catch(e){}"
    "function rdLabel(){var b=document.getElementById('themebtn');if(!b)return;"
    "var c=document.documentElement.getAttribute('data-theme');"
    "b.textContent=c=='light'?'\u2600 Light':c=='dark'?'\u263e Dark':'\u25d0 Auto';"
    "b.title=c?'Theme: '+c+' (click to change)':'Theme follows this device (click to change)';}"
    /* Asked when the language is changed to one the voice pack isn't in (data-vp = the pack's language). */
    "function rdVoice(s){return s.value!=s.getAttribute('data-vp')&&confirm('Also download the voice pack for this language, "
    "so the spoken messages (operator, weather, clock) are in it too? About 2 MB. If the project has none for this "
    "language yet, the English one is used.');}"
    "function rdTheme(){var r=document.documentElement,c=r.getAttribute('data-theme'),"
    "n=c=='light'?'dark':c=='dark'?'':'light';"
    "if(n)r.setAttribute('data-theme',n);else r.removeAttribute('data-theme');"
    "try{if(n)localStorage.setItem('rd-theme',n);else localStorage.removeItem('rd-theme');}catch(e){}"
    "rdLabel();}"
    "document.addEventListener('DOMContentLoaded',rdLabel);"
    /* Live readings. Each card that refreshes itself has its own "Update automatically" checkbox, off
     * unless this browser turned it on (kept in localStorage, nothing on the board). A poller takes one
     * reading when the page loads, then only while its box is ticked and the tab is visible. */
    "window.arLive=function(k){try{return localStorage.getItem('ar-live-'+k)==='1';}catch(e){return false;}};"
    "window.arLiveBox=function(k,run){var c=document.getElementById('live-'+k);"
    "if(!c)return function(){return false;};c.checked=window.arLive(k);"
    "c.addEventListener('change',function(){try{localStorage.setItem('ar-live-'+k,c.checked?'1':'0');}catch(e){}"
    "if(c.checked)run(1);});return function(){return c.checked;};};"
    "</script>";

/* While no time zone has ever been chosen, the first browser to open a page
 * offers its own (once per tab session). The board decides: it only accepts
 * a zone it can map to a rule, and only if none is chosen yet. */
static const char TZ_AUTO_JS[] =
    "<script>try{var z=Intl.DateTimeFormat().resolvedOptions().timeZone;"
    "if(z&&!sessionStorage.rdtz){sessionStorage.rdtz=1;"
    "fetch('/timezone_auto',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:'iana='+encodeURIComponent(z)}).then(function(r){return r.text()})"
    ".then(function(t){if(t=='set')location.reload()})}}catch(e){}</script>";

/* ---- Firmware updates from GitHub ----
 * The board never talks to GitHub itself (a TLS connection plus the
 * certificate list doesn't fit the firmware slot or the free RAM). Your
 * browser does: it reads a small manifest (latest.json) from the repo's
 * `firmware` branch, compares versions, and on "Install" downloads the
 * right image and posts it to /ota_upload, the same upload as picking the
 * file by hand -- with the same checks: a valid image, built for this board,
 * and automatic rollback if it doesn't boot. release/release.py in the
 * firmware folder builds and publishes the manifest and images. For testing, or
 * hosting your own builds, localStorage.arFwUrl overrides the manifest address
 * (set it from the browser's console). */
/* The update slots grew (partitions.csv: 2 MB -> 3 MB on 16 MB boards, 2.25 MB
 * on 8 MB). A board still on the old table can't take web-page updates --
 * the table can't change over the air -- until it is reflashed over USB. */
static uint32_t ota_slot_bytes(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run ? run->size : 0;
}

static bool ota_layout_current(void)
{
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    uint32_t need = flash >= (16u << 20) ? 0x300000u : 0x240000u;
    return ota_slot_bytes() >= need;
}

#define FW_MANIFEST_URL AUTOUPDATE_MANIFEST_URL

static const char FW_UPDATE_JS[] =
"<script>(function(){"
"var A=window.arFw={ver:'%s',id:'%s',url:'%s',beta:%d};"
"try{var u0=localStorage.getItem('arFwUrl');if(u0)A.url=u0;}catch(e){}"
"A.burl=A.url.replace(/latest\\.json$/,'beta.json');"
/* [major, minor, patch, beta number]; a release sorts above its betas (1e9). */
"A.parse=function(s){var m=/^v?(\\d+)\\.(\\d+)\\.(\\d+)(-beta\\.(\\d+))?/.exec(s||'');"
"return m?[+m[1],+m[2],+m[3],m[5]?+m[5]:1e9]:null;};"
"A.newer=function(a,b){for(var i=0;i<4;i++){if(a[i]!==b[i])return a[i]>b[i];}return false;};"
"A.get=function(u){return fetch(u,{cache:'no-store'}).then(function(r){"
"if(!r.ok)throw new Error('HTTP '+r.status);return r.json();});};"
"A.res=function(m){var img=m.images&&m.images[A.id],lat=A.parse(m.version),cur=A.parse(A.ver);"
"return{manifest:m,image:img,latest:m.version,current:A.ver,beta:!!(lat&&lat[3]<1e9),"
"newer:!!(img&&lat&&(!cur||A.newer(lat,cur))),dev:!cur};};"
/* cb(err, the release to offer, the stable release). The beta channel offers
 * beta.json's release when it is newer than the stable one; no beta.json is fine. */
"A.check=function(cb){A.get(A.url).then(function(m){var s=A.res(m);if(!A.beta){cb(null,s,s);return;}"
"return A.get(A.burl).then(function(bm){var b=A.res(bm),bl=A.parse(bm.version),sl=A.parse(m.version);"
"cb(null,b.image&&bl&&(!s.image||!sl||A.newer(bl,sl))?b:s,s);},function(){cb(null,s,s);});"
"}).catch(function(e){cb(e);});};"
"A.install=function(res,prog,done){var base=res.manifest.base||A.url.replace(/[^\\/]*$/,'');"
"fetch(base+res.image.file,{cache:'no-store'}).then(function(r){"
"if(!r.ok)throw new Error('download failed: HTTP '+r.status);return r.blob();}).then(function(b){"
"if(res.image.size&&b.size!==res.image.size)throw new Error('download incomplete');"
"var fd=new FormData();fd.append('file',b,res.image.file);var x=new XMLHttpRequest(),sent=false;"
"x.open('POST','/ota_upload');"
"x.upload.onprogress=function(e){if(e.lengthComputable)prog(e.loaded/e.total);};"
"x.upload.onload=function(){sent=true;};"
"x.onload=function(){x.status===200?done(null):done(new Error(x.responseText||('HTTP '+x.status)));};"
"x.onerror=function(){sent?done(null):done(new Error('connection lost'));};x.send(fd);"
"}).catch(function(e){done(e);});};"
"A.bar=function(st,E){var w=document.createElement('div'),f=document.createElement('div');"
"w.className='progress-bar';w.style.marginTop='6px';f.className='progress-fill';w.appendChild(f);"
"st.parentNode.insertBefore(w,st.nextSibling);var t0=Date.now(),i=setInterval(function(){"
"var s=(Date.now()-t0)/1000;f.style.width=Math.min(95,s/E*95)+'%%';"
"st.textContent=s<E?'Restarting... about '+Math.max(1,Math.round(E-s))+' s':'Restarting... taking a little longer than usual';},500);"
"return function(){clearInterval(i);f.style.width='100%%';setTimeout(function(){w.remove();},1500);};};"
"A.waitBack=function(old,cb){var n=0,t=setInterval(function(){n++;"
"fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json();}).then(function(s){"
"clearInterval(t);cb(s.fw_version!==old,s.fw_version);}).catch(function(){});"
"if(n>45){clearInterval(t);cb(false,null);}},3000);};"
"var b=document.getElementById('fwnotice');if(!b||/\\/settings/.test(location.pathname)&&/tab=hardware/.test(location.search))return;"
"var K='arFwSeen',seen={};try{seen=JSON.parse(localStorage.getItem(K)||'{}');}catch(e){}"
"function show(v){if(seen.dismissed===v)return;"
"b.style.position='relative';b.style.paddingRight='2.4rem';"
"b.innerHTML='<span>Firmware <b>'+v+'</b> is available (this board has '+A.ver+').</span> "
"<a href=\"/settings?tab=hardware\" style=\"font-weight:700;font-size:1.2em;margin-left:.7em;text-decoration:underline\">Update now</a>"
"<a href=\"#\" id=\"fwdismiss\" title=\"Hide until the next release\" aria-label=\"Hide until the next release\" "
"style=\"position:absolute;top:.2rem;right:.7rem;font-size:1.4em;line-height:1.2;text-decoration:none;opacity:.65\">&times;</a>';"
"b.style.display='block';document.getElementById('fwdismiss').onclick=function(ev){ev.preventDefault();"
"seen.dismissed=v;try{localStorage.setItem(K,JSON.stringify(seen));}catch(e){}b.style.display='none';};}"
"if(seen.t&&Date.now()-seen.t<3600000&&seen.id===A.id&&seen.cur===A.ver&&seen.ch===A.beta){if(seen.newer)show(seen.latest);return;}"
"A.check(function(e,r){if(e)return;seen.t=Date.now();seen.id=A.id;seen.cur=A.ver;seen.ch=A.beta;seen.newer=r.newer;seen.latest=r.latest;"
"try{localStorage.setItem(K,JSON.stringify(seen));}catch(x){}if(r.newer)show(r.latest);});"
"})();</script>";

/* ---- low memory ----
 * A board with a Bluetooth module, a microSD card and the games set up can run so short of memory that an
 * audio upload or a software update fails, or the board restarts. Warn when it has come close: memory fell
 * below MEM_LOW_MIN at some point since it started (the lowest point is what crashes), or is below
 * MEM_LOW_NOW right now. Dismiss hides it until the next restart. HTTPS downloads (weather, updates,
 * the VoIP provisioner) dip to 8-17 KB by design, with the echo cancellers' buffers handed back for
 * the handshake; that's expected, so the line is drawn below it. (Phrase lists aren't a tip: a
 * list keeps only 2 bytes per phrase in memory; text and audio stay on flash.) */
#define MEM_LOW_MIN (4 * 1024)
#define MEM_LOW_NOW (20 * 1024) /* a slow Wi-Fi link holds page buffers longer and dips into the 20s */
static bool s_mem_warn_dismissed;

bool webui_memory_low(void)
{
    /* Downloads (speech, weather, provisioner) dip far lower by design and are left out. */
    return mem_low_point() < MEM_LOW_MIN || (!mem_job_active() && esp_get_free_heap_size() < MEM_LOW_NOW);
}

static int append_memory_banner(char *buf, size_t cap, int off)
{
    if (s_mem_warn_dismissed || !webui_memory_low()) return off;
    /* What this board could turn off, biggest first. */
    char tips[480];
    int t = 0;
    tips[0] = '\0';
    bt_companion_status_t bt = bt_companion_get_status();
    if (bt.enabled)
        t += snprintf(tips + t, sizeof(tips) - t, "<li>%s</li>",
                      i18n_str("hazard.low_memory.bt", "Turn off Bluetooth if you don't use it (<a href=\"/settings?tab=bluetooth\">"
                               "Settings &rarr; Bluetooth</a>): it uses the most."));
    hunt_cfg_t hc;
    hunt_get_cfg(&hc);
    if ((hc.enabled || hunt_count() > 0) && t < (int)sizeof(tips))
        t += snprintf(tips + t, sizeof(tips) - t, "<li>%s</li>",
                      i18n_str("hazard.low_memory.hunt", "Turn off the scavenger hunt and delete its steps if you're not "
                               "running one (<a href=\"/settings?tab=hunt\">Settings &rarr; Scavenger hunt</a>)."));
    return appendf(buf, cap, off,
        "<div class=\"hazard-banner\">%s (%u KB free now, %u KB at the lowest since it started)"
        "%s%s%s"
        "<form method=\"POST\" action=\"/memory_warning\" style=\"display:inline;margin-left:.5em\">"
        "<button type=\"submit\">%s</button></form></div>",
        i18n_str("hazard.low_memory",
                 "&#9888; This board is running low on memory. Uploading audio or updating its software can "
                 "fail, and it may restart."),
        (unsigned)(esp_get_free_heap_size() / 1024), (unsigned)(esp_get_minimum_free_heap_size() / 1024),
        tips[0] ? "<ul style=\"margin:.4em 0 0 1.2em\">" : "", tips, tips[0] ? "</ul>" : "",
        i18n_str("hazard.low_memory_dismiss", "Dismiss"));
}

/* POST /memory_warning -- hide the low-memory banner until the next restart. */
static esp_err_t memory_warning_handler(httpd_req_t *req)
{
    char body[32];
    if (req->content_len > 0 && req->content_len < sizeof(body)) recv_all(req, body, req->content_len);
    s_mem_warn_dismissed = true;
    return redirect_to(req, "/");
}

static int append_fw_update_script(char *buf, size_t cap, int off)
{
    if (!ota_layout_current()) return off;   /* no banner: it couldn't be acted on */
    off = appendf(buf, cap, off, "<div id=\"fwnotice\" class=\"hazard-banner\" style=\"display:none\"></div>");
    return appendf(buf, cap, off, FW_UPDATE_JS, esp_app_get_description()->version, BOARD_IMAGE_ID, FW_MANIFEST_URL,
                   autoupdate_get().beta ? 1 : 0);
}

#define PILL_GITHUB_PATH "M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 2.2.82.64-.18 1.32-.27 2-.27.68 0 1.36.09 2 .27 1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.013 8.013 0 0016 8c0-4.42-3.58-8-8-8z"
#define PILL_DISCORD_PATH "M20.317 4.3698a19.7913 19.7913 0 00-4.8851-1.5152.0741.0741 0 00-.0785.0371c-.211.3753-.4447.8648-.6083 1.2495-1.8447-.2762-3.68-.2762-5.4868 0-.1636-.3933-.4058-.8742-.6177-1.2495a.077.077 0 00-.0785-.037 19.7363 19.7363 0 00-4.8852 1.515.0699.0699 0 00-.0321.0277C.5334 9.0458-.319 13.5799.0992 18.0578a.0824.0824 0 00.0312.0561c2.0528 1.5076 4.0413 2.4228 5.9929 3.0294a.0777.0777 0 00.0842-.0276c.4616-.6304.8731-1.2952 1.226-1.9942a.076.076 0 00-.0416-.1057c-.6528-.2476-1.2743-.5495-1.8722-.8923a.077.077 0 01-.0076-.1277c.1258-.0943.2517-.1923.3718-.2914a.0743.0743 0 01.0776-.0105c3.9278 1.7933 8.18 1.7933 12.0614 0a.0739.0739 0 01.0785.0095c.1202.099.246.1981.3728.2924a.077.077 0 01-.0066.1276 12.2986 12.2986 0 01-1.873.8914.0766.0766 0 00-.0407.1067c.3604.698.7719 1.3628 1.225 1.9932a.076.076 0 00.0842.0286c1.961-.6067 3.9495-1.5219 6.0023-3.0294a.077.077 0 00.0313-.0552c.5004-5.177-.8382-9.6739-3.5485-13.6604a.061.061 0 00-.0312-.0286zM8.02 15.3312c-1.1825 0-2.1569-1.0857-2.1569-2.419 0-1.3332.9555-2.4189 2.157-2.4189 1.2108 0 2.1757 1.0952 2.1568 2.419 0 1.3332-.9555 2.4189-2.1569 2.4189zm7.9748 0c-1.1825 0-2.1569-1.0857-2.1569-2.419 0-1.3332.9554-2.4189 2.1569-2.4189 1.2108 0 2.1757 1.0952 2.1568 2.419 0 1.3332-.946 2.4189-2.1568 2.4189z"

/* What a page's <head> needs for the browser to translate it (tr.js): nothing for English or for a
 * language whose dictionary isn't on this board. The page stays hidden until the text is swapped (at
 * most 1.5 s), so English doesn't flash first. trvars: values that appear inside sentences. */
static const char *tr_head(void)
{
    static char out[420];   /* pages are built on the one web server task */
    char lang[8];
    board_language_get(lang, sizeof(lang));
    if (strcmp(lang, "en") == 0 || !ui_language_available(lang)) return "";
    char raw[40], name[40 * 6], host[80];
    wifi_live_name(raw, sizeof(raw));
    html_escape(raw, name, sizeof(name));
    wifi_live_hostname(host, sizeof(host));
    snprintf(out, sizeof(out),
             "<meta name=\"trvars\" content=\"host=%s.local;name=%s\">"
             "<style id=\"trh\">body{visibility:hidden}</style>"
             "<script src=\"/static/tr.js\" defer></script>", host, name);
    return out;
}

static int append_page_head(char *buf, size_t cap, int off, const char *page_title,
                             const char *active_href, bool auto_refresh)
{
    /* Board name leads the <title> and the header so a browser tab / glance
     * tells several boards on one LAN apart (that's the whole point of the
     * name). "Analog Redial" drops to a subtitle. */
    char name[40];
    wifi_live_name(name, sizeof(name));
    off = appendf(buf, cap, off,
        "<!doctype html><html><head><meta charset=\"utf-8\"><title>%s \xc2\xb7 %s</title>"
        "%s"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<link rel=\"icon\" href=\"/favicon.ico?v=2\" sizes=\"any\">"
        "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/static/favicon.svg?v=2\">"
        "<link rel=\"stylesheet\" href=\"/static/style.css\">%s%s%s</head><body>"
        "<header><h1><span class=\"v\">%s</span> <span class=\"dot\">%s</span></h1><nav>",
        name, page_title, auto_refresh ? "<meta http-equiv=\"refresh\" content=\"5\">" : "",
        THEME_JS, board_timezone_is_chosen() ? "" : TZ_AUTO_JS, tr_head(),
        name, i18n_str("header.subtitle", "Analog Redial"));
    for (size_t i = 0; i < NAV_TABS_N; i++) {
        bool active = strcmp(NAV_TABS[i].href, active_href) == 0;
        off = appendf(buf, cap, off,
            "<a%s href=\"%s\">%s</a>", active ? " class=\"active\"" : "",
            NAV_TABS[i].href, i18n_str(NAV_TABS[i].i18n_key, NAV_TABS[i].label));
    }
    /* Language picker: lives inside <nav> (not as a 3rd <header> child --
     * see append_page_head()'s git history for why that broke the
     * space-between flex layout once already) so it just flows after the
     * last tab. Auto-submits on change; language_set_handler() bounces back
     * to whichever page this was, via Referer. Only a UI-language/prompt-
     * accent selector today -- see i18n.h for what "changes the UI
     * language" actually means right now (nothing yet but the tone accent;
     * this is the visible seam for when that's built out). */
    char cur_lang[8];
    board_language_get(cur_lang, sizeof(cur_lang));
    /* Docs (GitHub) and support/community (Discord) pills with logo icons. */
    off = appendf(buf, cap, off,
        "<a class=\"pill\" href=\"https://github.com/InaccurateLabs/Analog-Redial\" "
        "target=\"_blank\" rel=\"noopener\" title=\"Project on GitHub: docs, source and issues\">"
        "<svg viewBox=\"0 0 16 16\" aria-hidden=\"true\"><path d=\"%s\"/></svg>GitHub</a>"
        "<a class=\"pill\" href=\"https://discord.gg/zEZkqfcxqE\" "
        "target=\"_blank\" rel=\"noopener\" title=\"Support and community on Discord\">"
        "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"%s\"/></svg>Discord</a>",
        PILL_GITHUB_PATH, PILL_DISCORD_PATH);
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/language_set\" class=\"langpick\"><input type=\"hidden\" name=\"voice\">"
        "<select name=\"lang\" data-vp=\"%s\" onchange=\"if(this.options[this.selectedIndex].getAttribute('data-get')){"
        "location.href='/settings?tab=general&get='+this.value+'#language';return;}"
        "this.form.voice.value=rdVoice(this)?'1':'';this.form.submit()\" "
        "title=\"Language\" data-notr>", voice_pack_lang());
    off = append_language_options(buf, cap, off, cur_lang, true);
    off = appendf(buf, cap, off,
        "</select></form>"
        "<button type=\"button\" id=\"themebtn\" class=\"themebtn\" onclick=\"rdTheme()\">"
        "\xe2\x97\x90 Auto</button></nav></header><div class=\"hazards\">");

    /* Shown on every page (this function is every page's shared head) --
     * see board_sd_line1_conflict()'s own doc comment (board.h) for why
     * this specific combination gets a loud banner instead of staying
     * silent, and why line 1 has already been powered down by the time
     * anyone sees this (app_main.c's periodic check, not this render). */
    if (wifi_ap_is_forced()) {
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">%s</div>",
            i18n_str("hazard.rescue_ap",
                     "&#128246; Direct mode: this board is running its own Wi-Fi network "
                     "instead of joining yours (the BOOT button was held, or &ldquo;configure "
                     "directly&rdquo; was chosen). Everything here works normally. Saved Wi-Fi "
                     "is untouched &mdash; reboot (Settings &rarr; Hardware &rarr; Reset, or "
                     "unplug it) to rejoin it."));
    }
    if (board_power_warning()) {
        board_restart_stats_t rs;
        board_restart_stats_get(&rs);
        char msg[480];
        snprintf(msg, sizeof(msg),
            i18n_str("hazard.brownout",
                     "&#128267; This board restarted because its power supply dipped too low "
                     "(a brownout) — %u time(s) so far. Calls and clips can cut out before that "
                     "happens. Use a 5 V supply rated 2 A or more; some battery packs and weak "
                     "USB ports can't keep up. Details in <a href=\"/settings?tab=hardware\">"
                     "Settings &rarr; Hardware</a>."),
            (unsigned)rs.brownouts);
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">%s"
            "<form method=\"POST\" action=\"/power_warning\" style=\"display:inline;margin-left:.5em\">"
            "<input type=\"hidden\" name=\"action\" value=\"dismiss\">"
            "<button type=\"submit\">%s</button></form></div>",
            msg, i18n_str("hazard.brownout_dismiss", "Dismiss"));
    }
    if (rtp_jitter_buffer_suggested()) {
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">%s"
            "<form method=\"POST\" action=\"/jitter_buffer\" style=\"display:inline;margin-left:.5em\">"
            "<input type=\"hidden\" name=\"form\" value=\"1\">"
            "<input type=\"hidden\" name=\"enabled\" value=\"1\">"
            "<button type=\"submit\">%s</button></form>"
            "<form method=\"POST\" action=\"/jitter_buffer\" style=\"display:inline;margin-left:.5em\">"
            "<input type=\"hidden\" name=\"action\" value=\"dismiss\">"
            "<button type=\"submit\">%s</button></form></div>",
            i18n_str("hazard.jitter_buffer",
                     "&#128246; The last network call kept breaking up: packets arrived in bursts "
                     "with gaps over Wi-Fi. A jitter buffer smooths this out, for a little more "
                     "delay. Details in <a href=\"/settings?tab=diag#jitbuf\">Diagnostics &rarr; "
                     "Call diagnostics</a>."),
            i18n_str("hazard.jitter_buffer_on", "Turn it on"),
            i18n_str("hazard.jitter_buffer_dismiss", "Don't suggest again"));
    }
    if (board_sd_line1_conflict()) {
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">%s</div>",
            i18n_str("hazard.sd_line1_conflict",
                     "&#9888; microSD card detected, but this board is configured for 2 lines "
                     "— microSD and line 2 share the same wiring and can't both be active. "
                     "Line 2 has been disabled until this is fixed: remove the card, or "
                     "reconfigure this board in <a href=\"/settings?tab=hardware#hwconfig\">Settings "
                     "&rarr; Hardware &rarr; Board hardware</a> if it's actually meant to be single-line + microSD."));
    }
    if (board_hw_mismatch()) {
        off = appendf(buf, cap, off, "<div class=\"hazard-banner\">");
        off = appendf(buf, cap, off,
            i18n_str("hazard.board_hw_mismatch",
                     "&#9888; This is a <b>%s</b> board, but its firmware is built for <b>%s</b>. "
                     "Their pins differ, so phone lines and the microSD card may not work. "
                     "Install the firmware for this board."),
            board_hw_rev_name(), board_pcb_variant_name());
        off = appendf(buf, cap, off, "</div>");
    } else if (board_type_mismatch()) {
        char recorded[16];
        board_type_recorded(recorded, sizeof(recorded));
        char mismatch_hint[420];
        snprintf(mismatch_hint, sizeof(mismatch_hint),
            i18n_str("hazard.board_type_mismatch",
                     "&#9888; This firmware is built for <b>%s</b>, but this board last "
                     "confirmed booting as <b>%s</b> — GPIO pin routing differs between board "
                     "types, so things like microSD or line 2 may silently misbehave. Reflash "
                     "the correct firmware, or if this board genuinely changed, confirm it in "
                     "<a href=\"/settings?tab=hardware\">Settings &rarr; Hardware</a> (Board type mismatch)."),
            board_pcb_variant_name(), recorded[0] ? recorded : "(unknown)");
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">%s</div>", mismatch_hint);
    }
    off = append_memory_banner(buf, cap, off);
    off = append_fw_update_script(buf, cap, off);
    off = appendf(buf, cap, off, "</div>");
    return off;
}

/* ---- WiFi provisioning (setup SoftAP) UI ---- */

static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500)); /* let the HTTP response flush first */
    esp_restart();
}

/* Shared by both SSID pickers (the captive setup page and Settings ->
 * General): fetches /api/wifi_scan into a <select id="ssid_select">, with an
 * "Other... (enter manually)" option that swaps in a plain text
 * #ssid_manual input -- only one of the two ever carries name="ssid" at a
 * time, so the form always POSTs a single unambiguous value. If the select
 * has a data-current attribute (the currently-configured SSID, set by
 * Settings' form -- empty/absent on the setup page, which has none yet) and
 * a scan doesn't find that network, falls back to manual mode pre-filled
 * with it rather than silently losing it from view. */
static const char *WIFI_SCAN_JS =
    "function wifiRenderOptions(sel,list,err){"
    "sel.innerHTML='';"
    "if(list.length){"
    "var ph=document.createElement('option');ph.value='';ph.textContent='Select a network\\u2026';"
    "ph.disabled=true;ph.selected=true;sel.appendChild(ph);"
    "list.forEach(function(n){var o=document.createElement('option');o.value=n.ssid;"
    "o.textContent=n.ssid+' ('+n.rssi+' dBm)'+(n.secured?' \\uD83D\\uDD12':'');o.dataset.secured=n.secured?'1':'';sel.appendChild(o);});"
    "}else{"
    "var o2=document.createElement('option');o2.value='';"
    "o2.textContent=err?'Scan failed \\u2013 enter manually below':'No networks found \\u2013 enter manually below';"
    "sel.appendChild(o2);"
    "}"
    "var other=document.createElement('option');other.value='__manual__';"
    "other.textContent='Other\\u2026 (enter manually)';sel.appendChild(other);"
    "var cur=sel.dataset.current;"
    "if(cur){"
    "var match=false;"
    "for(var i=0;i<sel.options.length;i++){if(sel.options[i].value===cur){sel.options[i].selected=true;match=true;break;}}"
    "if(!match){sel.value='__manual__';wifiSelectChange();document.getElementById('ssid_manual').value=cur;}"
    "}"
    "}"
    "function wifiRescan(){"
    "var sel=document.getElementById('ssid_select');"
    "sel.innerHTML='<option value=\"\">Scanning\\u2026</option>';"
    "fetch('/api/wifi_scan').then(function(r){return r.json();})"
    ".then(function(j){wifiRenderOptions(sel,j.networks||[],j.error);})"
    ".catch(function(){wifiRenderOptions(sel,[],true);});"
    "}"
    "function wifiSelectChange(){"
    "var sel=document.getElementById('ssid_select');"
    "var row=document.getElementById('ssid_manual_row');"
    "var man=document.getElementById('ssid_manual');"
    "if(sel.value==='__manual__'){"
    "row.style.display='';sel.removeAttribute('name');man.name='ssid';man.required=true;man.focus();"
    "}else{"
    "row.style.display='none';sel.name='ssid';man.removeAttribute('name');man.required=false;"
    "}"
    /* A secured network needs its password -- except re-saving the one we're
     * already on, where blank means "keep the saved password". */
    "var pw=sel.form&&sel.form.elements['password'];"
    "if(pw){var o=sel.options[sel.selectedIndex];"
    "pw.required=!!(o&&o.dataset.secured)&&sel.value!==(sel.dataset.current||'');}"
    "}"
    /* Settings keeps the network it's on in the list and scans only when asked (a scan takes ~3 s and
     * interrupts the connection); the setup page, with no network yet, scans at once. */
    "(function(){var sel=document.getElementById('ssid_select');"
    "if(sel.dataset.current===undefined){wifiRescan();return;}"
    "sel.innerHTML='';"
    "if(sel.dataset.current){var o=document.createElement('option');o.value=sel.dataset.current;"
    "o.textContent=sel.dataset.current;o.selected=true;sel.appendChild(o);}"
    "else{var e=document.createElement('option');e.value='';e.textContent='Select a network\\u2026';e.selected=true;e.disabled=true;sel.appendChild(e);}"
    "var m=document.createElement('option');m.value='__manual__';m.textContent='Other\\u2026 (enter manually)';sel.appendChild(m);"
    "wifiSelectChange();})();";

/* Recording a message or greeting only ever finishes at hang-up, well after
 * the page that started it was rendered -- there's no request/response to
 * hook a refresh onto. Poll instead: watch /api/status for any line
 * dropping OUT of RECORDING (a state telephony.c already reports, see
 * telephony_state_name()) and reload once that happens. Shared by the
 * Recordings page (211 messages) and the Hardware tab's Answering Machine
 * card (212 greetings) -- same signal either way, just different rows
 * waiting to update once it fires. */
static const char *RECORDING_RELOAD_JS =
    "(function(){"
    "var wasRecording=false,b=0;"
    "setInterval(function(){if(b)return;b=1;"
    "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
    "var recording=(d.lines||[]).some(function(l){return l.state==='RECORDING';});"
    "if(wasRecording&&!recording){location.reload();}"
    "wasRecording=recording;"
    "}).catch(function(){}).then(function(){b=0;});"
    "},2000);"
    "})();";

/* Shared by every "enable this feature" master checkbox (VOIP, Answering
 * Machine, Bluetooth, ...): shows/hides the rest of that feature's fields
 * based on the checkbox's live state, so unchecking it doesn't require a
 * round trip to the server just to see the rest of the section collapse.
 * Purely cosmetic -- the hidden fields are still part of the DOM (just
 * [hidden]), so whatever's in them still submits normally with their own
 * form's Save button. Each call site's initial [hidden] state is rendered
 * server-side from the actual persisted value, so this JS only needs to
 * handle live toggling after that, not an on-load sync. */
static const char *FEATURE_TOGGLE_JS =
    "function toggleSection(cb,id){var e=document.getElementById(id);if(e)e.hidden=!cb.checked;}";

/* Plain-English signal quality. Below about -75 dBm a 2.4 GHz link starts
 * dropping out, which looks like the board randomly vanishing. */
static const char *wifi_signal_label(int rssi)
{
    if (rssi >= -55) return "excellent";
    if (rssi >= -65) return "good";
    if (rssi >= -72) return "fair";
    return "weak — move the board or the router closer";
}

/* Setup page served on the SoftAP: an SSID picker (scanned live) + password
 * form. Kept minimal and self-contained (its own <form>, the shared
 * stylesheet) so it works before any network config exists. */
static esp_err_t wifi_setup_page(httpd_req_t *req)
{
    static const char *tmpl =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<title>Analog Redial \xc2\xb7 %s</title>"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<link rel=\"icon\" href=\"/favicon.ico?v=2\" sizes=\"any\">"
        "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/static/favicon.svg?v=2\">"
        "<link rel=\"stylesheet\" href=\"/static/style.css\"></head><body>"
        "<header><h1>Analog Redial <span class=\"dot\">%s</span></h1></header>"
        "<main class=\"auth-page\"><div class=\"auth-card\">"
        "<h1>%s</h1>"
        "<p class=\"hint\">%s</p>"
        "<form method=\"POST\" action=\"/wifi_set\" class=\"settings-form\">"
        "<label>%s"
        "<select id=\"ssid_select\" name=\"ssid\" required autofocus onchange=\"wifiSelectChange()\">"
        "<option value=\"\">%s\xe2\x80\xa6</option>"
        "</select></label>"
        "<div id=\"ssid_manual_row\" style=\"display:none\"><label>%s"
        "<input id=\"ssid_manual\" placeholder=\"%s\" autocomplete=\"off\"></label></div>"
        "<p class=\"hint\"><a href=\"#\" onclick=\"wifiRescan();return false;\">%s</a></p>"
        "<noscript><label>%s <input name=\"ssid\" required></label></noscript>"
        "<label>%s <input type=\"password\" name=\"password\" "
        "placeholder=\"%s\"></label>"
        "<label>%s <input name=\"name\" maxlength=\"31\" autocomplete=\"off\" "
        "placeholder=\"%s\"></label>"
        "<label>%s<select name=\"lang\">%s</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">"
        "%s</button></div>"
        "</form>"
        "<p class=\"hint\"><a href=\"/direct\">%s</a></p>"
        "</div></main>"
        "<script>%s</script>"
        "</body></html>";

    const char *setup_title = i18n_str("wifisetup.title", "WiFi setup");
    const char *connect_h1 = i18n_str("wifisetup.h1", "Connect to your WiFi");
    const char *intro = i18n_str("wifisetup.intro",
        "Enter your home network so the phone can join it. It'll reboot and connect; this "
        "setup network then disappears.");
    const char *ssid_label = i18n_str("general.wifi.ssid_label", "SSID");
    const char *network_name_label = i18n_str("wifisetup.network_name", "Network name (SSID)");
    const char *scanning = i18n_str("general.wifi.scanning", "Scanning for nearby networks");
    const char *enter_network = i18n_str("general.wifi.enter_network", "Enter network name");
    const char *rescan = i18n_str("general.wifi.rescan", "Scan for Wi-Fi networks");
    const char *password_label = i18n_str("general.wifi.password_label", "Password");

    /* Language belongs here rather than only in the header: this page is the
     * first thing a new owner sees, and picking it now means the rest of
     * setup is already in their language. */
    char lang_opts[800] = "";
    {
        char cur[8];
        board_language_get(cur, sizeof(cur));
        append_language_options(lang_opts, sizeof(lang_opts), 0, cur, false);
    }
    const char *lang_label = i18n_str("wifisetup.language", "Language");
    const char *password_placeholder = i18n_str("general.wifi.password_placeholder",
        "leave blank for an open network");
    /* Optional: blank keeps "phone" (phone1, phone2... if another board
     * already answers to it -- wifi_apply_hostname()'s mDNS check). */
    const char *name_label = i18n_str("wifisetup.name_label", "Board name (optional)");
    const char *name_placeholder = i18n_str("wifisetup.name_placeholder",
        "leave blank for default");
    const char *save_connect = i18n_str("wifisetup.save_connect", "Save & connect");
    const char *direct_link = i18n_str("wifisetup.direct",
        "Configure directly (stay on this network, no home Wi-Fi)");

    /* Measure the finished page, then allocate exactly that. The size used
     * to be a hand-kept sum of every argument's length; the language
     * selector was added without being counted, the page came out ~450
     * bytes short, and the cut fell on the closing <script> -- so the
     * network list sat at "Scanning..." forever and no scan was ever
     * requested. Measuring can't drift out of date that way. */
#define SETUP_PAGE_ARGS setup_title, setup_title, connect_h1, intro, \
        network_name_label, scanning, network_name_label, enter_network, rescan, \
        ssid_label, password_label, password_placeholder, name_label, name_placeholder, \
        lang_label, lang_opts, save_connect, direct_link, WIFI_SCAN_JS
    int len = snprintf(NULL, 0, tmpl, SETUP_PAGE_ARGS);
    char *buf = (len > 0) ? malloc((size_t)len + 1) : NULL;
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    snprintf(buf, (size_t)len + 1, tmpl, SETUP_PAGE_ARGS);
#undef SETUP_PAGE_ARGS

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, buf);
    free(buf);
    return ESP_OK;
}

/* GET /direct -- "configure directly" on the setup page: use the dashboard over
 * the board's own Wi-Fi network (192.168.4.1) without choosing a home network. */
static esp_err_t direct_handler(httpd_req_t *req)
{
    wifi_ap_use_directly();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Direct mode</title><body style=\"font:16px system-ui;margin:2em auto;max-width:30em;padding:0 1em\">"
        "<h2>Direct mode is on</h2>"
        "<p>This small sign-in window should close in a few seconds. Then open "
        "<b>http://192.168.4.1/</b> in your normal browser, where you can resize the window.</p>"
        "<p><a href=\"http://192.168.4.1/\">Continue here instead</a></p></body>");
    return ESP_OK;
}

/* Catch-all for the captive portal: any unmatched URL while provisioning
 * bounces to the setup page, which makes the OS "sign in to network" sheet
 * appear. Registered last so real routes match first. Outside provisioning
 * it's just a normal 404. */
static esp_err_t catchall_handler(httpd_req_t *req)
{
    /* Direct mode: answer the OS's "is there internet?" probes as if there
     * were, so the small non-resizable sign-in window closes by itself and
     * the dashboard is used in a normal, resizable browser window. */
    if (wifi_is_provisioning() && wifi_ap_is_forced()) {
        if (strstr(req->uri, "generate_204") || strstr(req->uri, "gen_204")) {
            httpd_resp_set_status(req, "204 No Content");
            httpd_resp_send(req, NULL, 0);
            return ESP_OK;
        }
        if (strstr(req->uri, "hotspot-detect") || strstr(req->uri, "library/test/success")) {
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
            return ESP_OK;
        }
        if (strstr(req->uri, "connecttest") || strstr(req->uri, "ncsi")) {
            httpd_resp_sendstr(req, "Microsoft Connect Test");
            return ESP_OK;
        }
    }
    if (wifi_is_provisioning()) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    httpd_resp_send_404(req);
    return ESP_OK;
}

/* Shared with index_handler(), which needs to know this BEFORE calling
 * append_page_head() -- see that call site's comment on why the Status
 * page's usual 5s auto-refresh has to be off while this banner has live
 * form fields on it. */
static bool first_boot_banner_needed(void)
{
    return !(board_name_is_set() && board_hw_config_is_set());
}

/* First-boot setup banner, shown on the Status page only while there's
 * still something a human hasn't reviewed: the board name (board_name_get()
 * returns CONFIG_MDNS_HOSTNAME until board_name_set()
 * is called at least once) and/or, on SMD boards, the line2/microSD
 * hardware config (board_hw_config_is_set() -- see board.h). Hardware
 * already WORKS out of the box via board_hw_config_autodetect()'s guess
 * (board.c, run once at boot before ag1170_init()); this is just asking for
 * a one-time human look, not gating function on it. Disappears for good
 * once both are confirmed -- no dismiss button, nothing to re-show. */
static int append_first_boot_banner(char *buf, size_t cap, int off)
{
    if (!first_boot_banner_needed()) return off;
    bool name_done = board_name_is_set();
    bool hw_done = board_hw_config_is_set();

    char name[40];
    wifi_live_name(name, sizeof(name));

    off = appendf(buf, cap, off,
        "<div class=\"card wide firstboot\"><h2>%s</h2>"
        "<p class=\"hint\">%s</p>",
        i18n_str("firstboot.title", "First-time setup"),
        i18n_str("firstboot.intro", "Quick one-time check — confirm these and this won't show again."));

    if (!name_done) {
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/board_name\" class=\"settings-form\">"
            "<label>%s "
            "<input name=\"name\" value=\"%s\" maxlength=\"31\" required></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">"
            "%s</button></div>"
            "</form>",
            i18n_str("firstboot.name.label",
                     "Board name (shows up in the UI/logs, and as the <name>.local address)"),
            name, i18n_str("firstboot.name.button", "Confirm name"));
    }

    if (!hw_done) {
        board_hw_config_t cfg = board_hw_config_get();
#if BOARD_LINE1_ON_EXPANDER
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/board_hw_set\" class=\"settings-form\">"
            "<label>%s"
            "<select name=\"variant\">"
            "<option value=\"2line\"%s>Two phone lines + microSD card</option>"
            "<option value=\"1line_sd\"%s>One phone line + microSD card</option>"
            "</select></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">"
            "%s</button></div>"
            "</form>"
            "<p class=\"hint\">%s</p>",
            i18n_str("firstboot.hw.label_v6", "Hardware type — is the second phone line's AG1171 fitted?"),
            cfg.num_lines > 1 ? " selected" : "",
            cfg.num_lines == 1 ? " selected" : "",
            i18n_str("firstboot.hw.button", "Confirm hardware type"),
            i18n_str("firstboot.hw.hint", "Pre-selected from onboard signals so it should already "
                     "be right and working — just double-check it matches what you actually "
                     "built before confirming."));
#else
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/board_hw_set\" class=\"settings-form\">"
            "<label>%s"
            "<select name=\"variant\">"
            "<option value=\"2line\"%s>Two phone lines</option>"
            "<option value=\"1line_sd\"%s>One phone line + microSD card</option>"
            "<option value=\"1line_nosd\"%s>One phone line + pin outputs (no microSD)</option>"
            "</select></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">"
            "%s</button></div>"
            "</form>"
            "<p class=\"hint\">%s</p>",
            i18n_str("firstboot.hw.label", "Hardware type — this board carries either a second "
                     "phone line or a microSD card, never both"),
            cfg.num_lines > 1 ? " selected" : "",
            (cfg.num_lines == 1 && cfg.has_microsd) ? " selected" : "",
            (cfg.num_lines == 1 && !cfg.has_microsd) ? " selected" : "",
            i18n_str("firstboot.hw.button", "Confirm hardware type"),
            i18n_str("firstboot.hw.hint", "Pre-selected from onboard signals so it should already "
                     "be right and working — just double-check it matches what you actually "
                     "built before confirming."));
#endif
    }

    off = appendf(buf, cap, off, "</div>");
    return off;
}

static int append_home_peers_table(char *buf, size_t cap, int off);

/* Status page: this board's own numbers and the phones it can call. */
static int append_status_calls_card(char *buf, size_t cap, int off)
{
    int lines = board_hw_config_get().num_lines > 1 ? 2 : 1;
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2><p class=\"hint\">%s</p>",
        i18n_str("status.calls.title", "Call another phone"),
        i18n_str("status.calls.hint",
                 "Phones on other Analog Redial boards on this Wi-Fi network: pick up and dial "
                 "the number. No server or internet needed."));
    for (int l = 0; l < lines; l++) {
        const char *num = homecall_number(l);
        char label[48];
        snprintf(label, sizeof(label),
                 lines > 1 ? i18n_str("status.calls.line_number", "Line %d's number")
                           : i18n_str("status.calls.number", "This phone's number"), l + 1);
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s%s%s</span></div>",
            label, num[0] ? "<code>" : "",
            num[0] ? num : i18n_str("status.calls.none", "none: other phones can't call it"),
            num[0] ? "</code>" : "");
    }
    off = append_home_peers_table(buf, cap, off);
    return appendf(buf, cap, off,
        "<p class=\"hint\"><a href=\"/settings?tab=voip#homeline0\">%s</a></p></div>",
        i18n_str("status.calls.settings", "Choose this board's numbers in Settings \xe2\x86\x92 VOIP"));
}

static esp_err_t index_handler(httpd_req_t *req)
{
    s_viewer_signed_in = request_signed_in(req);
    /* A forced AP (BOOT-button rescue) already has credentials -- the point
     * of the gesture is reaching this dashboard, not re-provisioning, so
     * only the genuinely-unconfigured case gets the setup page. */
    if (wifi_is_provisioning() && !wifi_ap_is_forced()) return wifi_setup_page(req);

    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    int64_t uptime_s = esp_timer_get_time() / 1000000;
    char up_txt[24];
    fmt_duration((uint32_t)uptime_s, up_txt, sizeof(up_txt));
    char hb[16], su[16], sc[16];

    /* This page now also carries the merged Dial Guide cards (formerly
     * /guide) below the status/line cards and the activity panel -- sized
     * the same way guide_handler used to size itself, plus modest room for
     * everything above it (small: a handful of status rows + up to 20 short
     * activity entries, see append_activity_panel()). */
    dialplan_entry_info_t entries[40];
    size_t n = dialplan_list(entries, 40);
    char *buf = malloc(PAGE_CHUNK);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    size_t cap = PAGE_VIRTUAL_CAP;   /* streamed: see page_stream_begin() */
    page_stream_t ps;
    httpd_resp_set_type(req, "text/html");
    page_stream_begin(&ps, req, buf);

    /* The usual 5s auto-refresh (append_page_head()'s auto_refresh arg,
     * <meta http-equiv="refresh">) is a full page reload -- fine for a
     * read-only status display, but it wipes whatever's half-typed into the
     * first-boot banner's form fields below every few seconds. Off while
     * that banner has something to ask for; back on once both are
     * confirmed and the banner stops rendering for good. */
    int off = append_page_head(buf, cap, 0, i18n_str("nav.status", "Status"), "/", !first_boot_banner_needed());
    off = appendf(buf, cap, off,
        "</header>"
        "<main>"
        "<p class=\"tagline\">%s</p>"
        "<div class=\"cards\">",
        i18n_str("status.tagline", "Plain old telephone service exchange"));
    if (off > 0 && (size_t)off < cap) {
        off = append_first_boot_banner(buf, cap, off);
    }
    char ssid_esc[33 * 6];
    html_escape(wifi_get_ssid(), ssid_esc, sizeof(ssid_esc));
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        /* Connection status: used to live as a 3rd <header> child (a
         * "<span class=dot>" sibling of <h1>/<nav>), which broke the
         * header's flex space-between layout (nav needs to be the LAST
         * child to sit flush right) -- moved here since it's the same
         * information the System card already shows underneath. */
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s%s%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span><span class=\"v\">%s</span>, %d dBm (%s)</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s / %s%s</span></div>"
        "</div>",
        i18n_str("status.system.title", "System"),
        i18n_str("status.system.connection", "Connection"),
        net_is_up() ? (strcmp(net_link_name(), "eth") == 0 ? "Ethernet"
                                                              : i18n_str("status.system.connected", "connected"))
                    : i18n_str("status.system.disconnected", "disconnected"),
        net_is_up() ? " \xc2\xb7 " : "", net_is_up() ? ip : "",
        i18n_str("status.system.wifi", "WiFi"),
        wifi_get_ssid()[0] ? ssid_esc : i18n_str("status.system.not_configured", "(not configured)"),
        wifi_rssi(), wifi_signal_label(wifi_rssi()),
        i18n_str("status.system.uptime", "Uptime"), up_txt,
        i18n_str("status.system.free_heap", "Free heap"),
        fmt_bytes(esp_get_free_heap_size(), hb, sizeof(hb)),
        i18n_str("status.system.storage_used", "Storage used"),
        /* True uint64_t SD getters, not the saturating primary-backend ones
         * -- see the matching comment in recordings_page_handler(). */
        fmt_bytes(storage_sd_present() ? storage_used_bytes_sd() : storage_used_bytes_internal(), su, sizeof(su)),
        fmt_bytes(storage_sd_present() ? storage_cap_bytes_sd() : storage_cap_bytes_internal(), sc, sizeof(sc)),
        storage_using_sd() ? " (SD)" : " (internal flash)");

    int num_lines = board_hw_config_get().num_lines;
    for (int l = 0; l < num_lines && off > 0 && (size_t)off < cap; l++) {
        tel_state_t st = telephony_state(l);
        /* Caller ID is remote-supplied -- escape before rendering. */
        char cname[160], cnum[128], caller[300];
        html_escape(telephony_caller_name(l), cname, sizeof(cname));
        html_escape(telephony_caller_number(l), cnum, sizeof(cnum));
        if (cnum[0] && cname[0])      snprintf(caller, sizeof(caller), "%s (%s)", cname, cnum);
        else if (cnum[0])             snprintf(caller, sizeof(caller), "%s", cnum);
        else                          snprintf(caller, sizeof(caller), "%s", "&mdash;");

        char line_title[32];
        snprintf(line_title, sizeof(line_title), i18n_str("status.line.title", "Line %d"), l + 1);
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>%s</h2>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span class=\"pill %s\">%s</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
            "</div>",
            line_title, i18n_str("status.line.state", "State"), pill_class_for(st), telephony_state_name(st),
            i18n_str("status.line.last_number", "Last number"), telephony_last_number(l),
            st == TEL_RINGING ? i18n_str("status.line.incoming_call", "Incoming call")
                              : i18n_str("status.line.last_caller", "Last caller"),
            caller);
    }
    if (off > 0 && (size_t)off < cap) {
        off = append_status_calls_card(buf, cap, off);
    }
    if (off > 0 && (size_t)off < cap) {
        off = appendf(buf, cap, off, "</div>" /* .cards */);
    }
    if (off > 0 && (size_t)off < cap) {
        off = append_activity_panel(buf, cap, off);
    }
    if (off > 0 && (size_t)off < cap) {
        off = appendf(buf, cap, off, "<div class=\"cards\">");
    }
    off = append_dialguide_cards(buf, cap, off, entries, n);
    if (off > 0 && (size_t)off < cap) {
        off = appendf(buf, cap, off,
            "<div class=\"toolbar sub\">"
            "<a href=\"/api/log\">raw log</a>"
            "<a href=\"/api/status\">status JSON</a>"
            "<a href=\"/api/recordings\">recordings JSON</a>"
            "</div></main></body></html>");
    }

    page_stream_end(&ps);
    free(buf);
    return ESP_OK;
}

/* A "recording" is something the user recorded from a handset (211 "leave a
 * message" archives, named rec_*.wav). Everything else in the storage
 * partition -- operator.wav, clip_*.wav fun clips -- is a built-in/uploaded
 * asset, managed under Settings, not shown here. */
static bool is_user_recording(const char *name)
{
    return strncmp(name, "rec_", 4) == 0 || strncmp(name, "voicemail_", 10) == 0;
}

/* Dedicated Recordings page (Pi's /recordings): only user-recorded messages,
 * so it isn't cluttered with the operator/clip assets that live in the same
 * flat storage partition. Manage those under Settings -> Storage files. */
static esp_err_t recordings_page_handler(httpd_req_t *req)
{
    /* Recordings are people's messages: with a web password set, hearing,
     * downloading, listing or deleting them all need a sign-in (a browser is
     * sent to the sign-in page and comes back here). */
    if (!require_signed_in(req)) return ESP_OK;
    s_viewer_signed_in = true;
    telephony_messages_seen();   /* someone has now seen the list */
    /* Both backends, not just primary: unlike Settings -> Storage files
     * (which shows microSD and internal flash as separate, clearly-labeled
     * cards for management), this is the casual "your messages" page --
     * merging avoids a 211 recording made before a card was inserted just
     * vanishing from view once the card takes over as primary. SD entries
     * first since they're the newer ones in every practical case (a card
     * added partway through this board's life, not before). */
    storage_entry_t *entries = malloc(2 * STORAGE_LIST_MAX * sizeof(storage_entry_t));
    if (!entries) { httpd_resp_send_500(req); return ESP_FAIL; }
    size_t n = storage_sd_present() ? storage_list_sd(entries, STORAGE_LIST_MAX) : 0;
    n += storage_list_internal(entries + n, 2 * STORAGE_LIST_MAX - n);
    size_t shown = 0;
    for (size_t i = 0; i < n; i++) if (is_user_recording(entries[i].name)) shown++;

    /* 2048 base + 1024 for append_storage_table()'s one-time bulk-delete
     * <form> wrapper (measured ~746 bytes: outer form + hidden return_to +
     * header select-all checkbox + "Delete selected" row/JS -- 1024 leaves
     * real margin, not just enough). 600/row: measured a real row (32-char
     * STORAGE_MAX_NAME filename, worst case) at ~525 bytes -- the name is
     * repeated up to 6x (checkbox value, <code>, <audio> src, download
     * href, delete formaction, delete confirm text), which a flat
     * per-field guess undercounts fast. Confirmed truncating real device
     * output twice already (7247 and then 8147 of a page that needed
     * ~9600) before landing on these numbers from actual measurement
     * instead of another guess -- if this ever needs to change again,
     * measure a rendered row rather than estimating. */
    char *buf = malloc(PAGE_CHUNK);
    if (!buf) { free(entries); httpd_resp_send_500(req); return ESP_FAIL; }
    size_t cap = PAGE_VIRTUAL_CAP;   /* streamed: see page_stream_begin() */
    page_stream_t ps;
    httpd_resp_set_type(req, "text/html");
    page_stream_begin(&ps, req, buf);

    int off = append_page_head(buf, cap, 0, i18n_str("nav.recordings", "Recordings"), "/recordings", false);
    char recordings_h2[48];
    snprintf(recordings_h2, sizeof(recordings_h2), i18n_str("recordings.title", "Recordings (%u)"),
             (unsigned)shown);
    off = appendf(buf, cap, off,
        "</header><main>"
        "<div class=\"card\"><h2>%s</h2>"
        "<p class=\"hint\">%s</p>",
        recordings_h2,
        i18n_str("recordings.hint",
                 "Messages left with dial code 211. Built-in audio (operator, clips) is under "
                 "<a href=\"/settings\">Settings</a>."));
    {
        time_t now_t = time(NULL);
        struct tm lt;
        char zn[16];
        localtime_r(&now_t, &lt);
        strftime(zn, sizeof(zn), "%Z", &lt);
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Times are shown in %s. Change it under "
            "<a href=\"/settings?tab=general#timezone\">Settings &rarr; General &rarr; Time zone</a>.</p>",
            zn);
    }

    if (shown == 0) {
        off = appendf(buf, cap, off,
            "<div class=\"empty\">%s</div>",
            i18n_str("recordings.none_yet", "none yet \xe2\x80\x94 dial 211, leave a message, hang up"));
    } else {
        /* Same table renderer Settings -> Storage uses, filtered to rec_*
         * names and with the "Recorded" column turned on -- see
         * append_storage_table()'s own doc comment. Gets duration, a
         * readable timestamp, download, and delete for free instead of this
         * page's old hand-rolled Name/Size/Play-only table. */
        off = append_storage_table(buf, cap, off, entries, n, "rec_", true, "/recordings");
    }
    if (off > 0 && (size_t)off < cap) {
        char su[16], sc[16];
        bool sd = storage_sd_present();
        /* True uint64_t SD getters here, not the primary-backend
         * storage_used_bytes()/storage_cap_bytes() -- those saturate at
         * SIZE_MAX (~4.29 GB) for a bigger card (see storage.c), which would
         * under-report a real card's capacity right next to the Hardware
         * tab's correct figure for the same card. */
        off = appendf(buf, cap, off,
            "</div>"
            "<p class=\"hint\">%s: %s / %s%s. %s "
            "<a href=\"/api/recordings\">%s</a>.</p>"
            "<script>%s</script>"
            "</main></body></html>",
            i18n_str("recordings.storage_label", "Storage"),
            fmt_bytes(sd ? storage_used_bytes_sd() : storage_used_bytes_internal(), su, sizeof(su)),
            fmt_bytes(sd ? storage_cap_bytes_sd() : storage_cap_bytes_internal(), sc, sizeof(sc)),
            sd ? " (SD)" : " (internal flash)",
            i18n_str("recordings.raw_list", "Raw list:"),
            i18n_str("recordings.json_link", "recordings JSON"),
            RECORDING_RELOAD_JS);
    }

    page_stream_end(&ps);
    free(buf);
    free(entries);
    return ESP_OK;
}

/* Tab set mirrors the Pi's settings.html (General / Operator / VOIP /
 * Inter-phone / Record message / Hardware) so the shape previews where each
 * section will land.
 * "Record & callback" (212-215) was part of this set too until it was
 * archived -- see docs/features.md "Archived features". Server-rendered via
 * ?tab=, not client JS: every other page in this component is a plain
 * server-rendered form, and a full reload per tab click keeps this page
 * consistent with that instead of adding another script tag. */
/* Six tabs, not the nine this once grew to: Operator and Record message
 * were each exactly one card (prompt text + audio upload) and Dial Codes is
 * "what plays for a code" already, so all three now render together under
 * "dialcodes" -- see the dispatch in settings_page_handler(). Inter-phone
 * was dropped outright: it only ever showed the 3xx dial codes read-only
 * with a "not editable here" hint -- identical data the merged Status
 * page's Dial Guide already shows, so the tab added a click with no unique
 * content.
 *
 * Storage was folded into Hardware for one round, then split back out: the
 * per-file WAV-duration parsing in append_storage_table() (open+read+parse
 * every recording/clip) is the single slowest thing in Settings, and the
 * one httpd worker task blocks on it for the whole render -- bundling it
 * with Hardware's cheap stat lookups (and, since then, Answering
 * Machine/Speaker/Echo/idle-power cards piling on top) made an already
 * heavy page render for multiple seconds, which is exactly the kind of
 * window that lets keep-alive connections pile up and exhaust the httpd
 * socket table (see webui_start()'s lru_purge_enable comment). Keeping it
 * a separate tab means visiting Hardware doesn't pay Storage's I/O cost,
 * and vice versa. */
/* The menu: every Settings page, in the sidebar's four headed groups. Pages
 * are still one server-rendered ?tab= each. */
typedef struct {
    const char *id; const char *label; const char *i18n_key;
    uint8_t side;   /* group in the sidebar: SIDE_GROUPS */
} settings_tab_t;
static const char *const SIDE_GROUPS[] = { "Phone", "Features", "Connect", "System" };
static const settings_tab_t SETTINGS_TABS[] = {
    { "phone",      "Lines",                  "settings.tab.lines",     0 },
    { "dialcodes",  "Dial codes",             "settings.tab.dialcodes", 0 },
    { "clock",      "Timer, alarm & weather", "settings.tab.clock",     1 },
    { "games",      "Phrase lists",           "settings.tab.games",     1 },
    { "hunt",       "Scavenger hunt (beta)",  "settings.tab.hunt",      1 },
    { "payphone",   "Payphone",               "settings.tab.payphone",  1 },
    { "voip",       "VoIP",                   "settings.tab.voip",      2 },
    { "bluetooth",  "Bluetooth",              "settings.tab.bluetooth", 2 },
    { "home",       "Home Assistant",         "settings.tab.home",      2 },
    { "osc",        "OSC (beta)",             "settings.tab.osc",       2 },
    { "general",    "General & Wi-Fi",        "settings.tab.general",   3 },
    { "hardware",   "Hardware & firmware",    "settings.tab.hardware",  3 },
    { "storage",    "Storage",                "settings.tab.storage",   3 },
    { "diag",       "Diagnostics",            "settings.tab.diag",      3 },
};
#define SETTINGS_TABS_N (sizeof(SETTINGS_TABS) / sizeof(SETTINGS_TABS[0]))

/* Home Assistant is on if ticked under Features, or (never chosen) if a
 * webhook or MQTT was already set up before that switch existed. */
static bool ha_feature_on(void)
{
    int f = board_feature_get("feat_ha");
    if (f >= 0) return f;
    char url[8];
    webhook_url_get(url, sizeof(url));
    return url[0] || mqtt_ha_get().enabled;
}

/* Top of an optional feature's tab: whether it's on, and either its switch
 * (`action` posts enabled=1 or nothing) or, for a feature that depends on
 * fitted hardware (`action` NULL), what turns it on. */
static int append_feature_bar(char *buf, size_t cap, int off, const char *name, bool on,
                              const char *action, const char *note_html)
{
    off = appendf(buf, cap, off,
        "<div class=\"card wide featurebar%s\">"
        "<div class=\"statusrow\"><span class=\"label\"><b>%s</b></span>"
        "<span class=\"pill %s\">%s</span></div>",
        on ? "" : " off", name, on ? "on" : "off", on ? "On" : "Off");
    if (action) {
        off = appendf(buf, cap, off,
            /* The hidden field: an unticked box alone sends an empty form, which some handlers refuse. */
            "<form method=\"POST\" action=\"%s\" class=\"settings-form\"><input type=\"hidden\" name=\"bar\" value=\"1\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> Enable %s</label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
            "</form>", action, on ? " checked" : "", name);
    }
    return appendf(buf, cap, off, "<p class=\"hint\">%s</p></div>", note_html);
}

static const char *tab_label(size_t i)
{
    return i18n_str(SETTINGS_TABS[i].i18n_key, SETTINGS_TABS[i].label);
}

/* The menu. Sidebar: opens the layout grid (closed by append_settings_end).
 * On a narrow screen it folds into a "Menu" button (a <details>). */
static int append_settings_tabs(char *buf, size_t cap, int off, const char *active)
{
    size_t act = 0;
    for (size_t i = 0; i < SETTINGS_TABS_N; i++) if (strcmp(SETTINGS_TABS[i].id, active) == 0) act = i;
    off = appendf(buf, cap, off,
        "<div class=\"settings-layout\"><aside class=\"settings-side\">"
        "<details class=\"side-menu\" id=\"sidemenu\" open><summary><span>Menu:</span> <b>%s</b></summary>", tab_label(act));
    for (size_t g = 0; g < sizeof(SIDE_GROUPS) / sizeof(SIDE_GROUPS[0]); g++) {
        off = appendf(buf, cap, off, "<div class=\"side-group\"><div class=\"side-head\">%s</div>", SIDE_GROUPS[g]);
        for (size_t i = 0; i < SETTINGS_TABS_N; i++) {
            if (SETTINGS_TABS[i].side != g) continue;
            off = appendf(buf, cap, off, "<a class=\"side-link%s\" href=\"/settings?tab=%s\">%s</a>",
                          i == act ? " active" : "", SETTINGS_TABS[i].id, tab_label(i));
        }
        off = appendf(buf, cap, off, "</div>");
    }
    return appendf(buf, cap, off,
        "</details>"
        "<script>if(matchMedia('(max-width:820px)').matches)document.getElementById('sidemenu').removeAttribute('open');"
        /* The header's height, so the sticky sidebar stops below it instead of sliding under it. */
        "(function(){var h=document.querySelector('header');if(!h)return;function f(){document.documentElement.style"
        ".setProperty('--hdr-h',h.offsetHeight+'px');}f();addEventListener('resize',f);})();</script>"
        "</aside><div class=\"settings-body\">");
}

static int append_settings_end(char *buf, size_t cap, int off)
{
    return appendf(buf, cap, off, "</div></div>");
}

static void mode_set_url(char *out, size_t out_len, const char *code, int line)
{
    if (line >= 0) snprintf(out, out_len, "/mode_set/%s/%d", code, line);
    else snprintf(out, out_len, "/mode_set/%s", code);
}

/* One card: a live pill for the mode's current value plus the two buttons
 * that set it explicitly, and an optional explanatory paragraph (NULL for
 * none). The phone's own dial codes (e.g. 921/922) always set state outright
 * rather than toggling it, so these buttons mirror that instead of offering
 * a single flip. */
static int append_mode_card_hint(char *buf, size_t cap, int off, const char *title,
                                 const char *pill_class, const char *state_label,
                                 const char *opt_a_label, const char *opt_a_code,
                                 const char *opt_b_label, const char *opt_b_code, int line,
                                 const char *hint)
{
    char url_a[32], url_b[32];
    mode_set_url(url_a, sizeof(url_a), opt_a_code, line);
    mode_set_url(url_b, sizeof(url_b), opt_b_code, line);
    return appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>"
        "<div class=\"toolbar sub\">"
        "<form method=\"POST\" action=\"%s\" style=\"display:inline\">"
        "<button type=\"submit\">%s</button></form>"
        "<form method=\"POST\" action=\"%s\" style=\"display:inline\">"
        "<button type=\"submit\">%s</button></form>"
        "</div>"
        "<p class=\"hint\">%s</p>"
        "</div>",
        title, i18n_str("general.current", "Current"), pill_class, state_label,
        url_a, opt_a_label, url_b, opt_b_label,
        hint ? hint
             : i18n_str("general.persists_hint",
                        "Persists to flash (NVS) and survives a reboot."));
}

/* Settings -> General: one URL the board POSTs line events to (webhook.h),
 * meant for a Home Assistant webhook trigger. */
static int append_webhook_card(char *buf, size_t cap, int off)
{
    char url[WEBHOOK_URL_MAX], eurl[WEBHOOK_URL_MAX * 6], st[64];
    webhook_url_get(url, sizeof(url));
    /* A Home Assistant webhook ID is the only thing guarding it: same rule as
     * the other secrets on these pages. */
    if (!s_viewer_signed_in) {
        return appendf(buf, cap, off,
            "<div class=\"card\"><h2>Webhook (Home Assistant)</h2>"
            "<p class=\"muted\">%s. Sign in to see or change it.</p></div>",
            url[0] ? "Set" : "Off");
    }
    html_escape(url, eurl, sizeof(eurl));
    int ls = webhook_last_status();
    if (!url[0])       snprintf(st, sizeof(st), "off");
    else if (ls == 0)  snprintf(st, sizeof(st), "on, nothing sent yet");
    else if (ls < 0)   snprintf(st, sizeof(st), "last send failed (%s)", esp_err_to_name(-ls));
    else               snprintf(st, sizeof(st), "last answer HTTP %d, %u sent", ls, webhook_sent_count());
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Webhook (Home Assistant)</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Current</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/webhook\" class=\"settings-form\">"
        "<label>URL <input type=\"text\" name=\"url\" value=\"%s\" maxlength=\"%d\" "
        "placeholder=\"http://homeassistant.local:8123/api/webhook/redial\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button>"
        "<button type=\"submit\" name=\"test\" value=\"1\">Send test event</button></div>"
        "</form>", st, eurl, WEBHOOK_URL_MAX - 1);
    off = append_hint(buf, cap, off,
        "Each pickup, hang-up, dial code, incoming ring and saved recording is POSTed "
        "here as JSON. Leave empty to turn it off.",
        "Plain http:// only. Body: {\"board\",\"event\",\"line\",\"detail\",\"time\"}; "
        "events are offhook, onhook, dial, wrong_number, ring, answering_machine, recording "
        "and test. Experimental: see docs/home-assistant.md.");
    return appendf(buf, cap, off, "</div>");
}

/* Settings -> OSC (osc.h): where events go, whether commands are taken,
 * and what was sent and received. */
static int append_osc_cards(char *buf, size_t cap, int off)
{
    osc_cfg_t c = osc_get();
    osc_stats_t st = osc_stats();
    if (!s_viewer_signed_in) {
        return appendf(buf, cap, off,
            "<div class=\"card\"><h2>OSC</h2><p class=\"muted\">%s. Sign in to see or change it.</p></div>",
            c.enabled ? "On" : "Off");
    }
    char ehost[OSC_HOST_MAX * 6], esent[48 * 6], ercv[48 * 6], status[96];
    html_escape(c.host, ehost, sizeof(ehost));
    html_escape(st.last_sent, esent, sizeof(esent));
    html_escape(st.last_received, ercv, sizeof(ercv));
    if (!c.enabled) snprintf(status, sizeof(status), "off");
    else if (!st.dest[0]) snprintf(status, sizeof(status), "can't find %.40s yet", c.host);
    else snprintf(status, sizeof(status), "sending to %s port %u", st.dest, (unsigned)c.port);
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Where to send</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Now</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/osc\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"action\" value=\"save\">"
        "<label>Computer (IP address or name) <input type=\"text\" name=\"host\" value=\"%s\" "
        "maxlength=\"%d\" placeholder=\"192.168.1.50\"></label>"
        "<label>Its OSC port <input type=\"number\" name=\"port\" min=\"1\" max=\"65535\" value=\"%u\"></label>"
        "<label><input type=\"checkbox\" name=\"accept\" value=\"1\"%s> Accept commands from that "
        "computer (ring a phone, run a pin code)</label>"
        "<label>This board's port for commands <input type=\"number\" name=\"lport\" min=\"1\" "
        "max=\"65535\" value=\"%u\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button>"
        "<button type=\"submit\" name=\"action\" value=\"test\"%s>Send a test message</button></div>"
        "</form>",
        status, ehost, OSC_HOST_MAX - 1, (unsigned)c.port, c.accept ? " checked" : "",
        (unsigned)c.listen_port, c.enabled ? "" : " disabled");
    off = appendf(buf, cap, off,
        "<div class=\"statusrow\"><span class=\"label\">Sent</span><span>%u</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">Received</span><span>%u%s%s</span></div>",
        (unsigned)st.sent, (unsigned)st.received, st.last_received[0] ? ", last " : "", ercv);
    if (st.send_failed)
        off = appendf(buf, cap, off, "<p class=\"hint\">%u messages couldn't be sent.</p>",
                      (unsigned)st.send_failed);
    if (st.last_sent[0])
        off = appendf(buf, cap, off, "<p class=\"hint\">Last sent: %s</p>", esent);
    if (st.refused)
        off = appendf(buf, cap, off, "<p class=\"hint\">%u messages ignored (commands off, or from "
                      "another computer).</p>", (unsigned)st.refused);
    off = appendf(buf, cap, off, "</div>");

    return appendf(buf, cap, off,
        "<div class=\"card\"><h2>Messages</h2>"
        "<p class=\"hint\">Lines are numbered as on this page (line1, line2).</p>"
        "<p><b>Sent</b></p><ul class=\"hint\">"
        "<li><code>/redial/line1/hook</code> 1 when the handset is lifted, 0 when it's hung up</li>"
        "<li><code>/redial/line1/offhook</code>, <code>onhook</code>, <code>dial</code> (the code "
        "dialed), <code>wrong_number</code>, <code>ring</code>, <code>answering_machine</code>, "
        "<code>recording</code>, <code>timer</code>, <code>alarm</code>, <code>coin</code>: "
        "one text argument with the detail</li>"
        "<li><code>/redial/test</code>: the test button above</li></ul>"
        "<p><b>Accepted</b> (with Accept commands ticked, from that computer only)</p><ul class=\"hint\">"
        "<li><code>/redial/line1/ring</code> <i>seconds</i>: ring the bell (1 to 15; "
        "only when the line is free, and not in quiet hours)</li>"
        "<li><code>/redial/line1/ringclip</code> <i>clip name</i>: ring, and play the clip to "
        "whoever answers</li>"
        "<li><code>/redial/pin/</code><i>code</i>: run a pin action from Dial codes</li>"
        "<li><code>/redial/ping</code>: answers <code>/redial/pong</code> with the board's name</li>"
        "</ul></div>");
}

/* Settings -> General: optional MQTT client with Home Assistant discovery
 * (mqtt_ha.h). Off by default; the checkbox starts and stops it at once. */
static int append_mqtt_card(char *buf, size_t cap, int off)
{
    mqtt_ha_cfg_t c = mqtt_ha_get();
    mqtt_ha_state_t ms = mqtt_ha_state();
    char st[96];
    if (!c.enabled)                snprintf(st, sizeof(st), "off");
    else if (ms == MQTT_HA_CONNECTED)
        { unsigned kb = (mqtt_ha_heap_cost() + 512) / 1024;
          if (kb) snprintf(st, sizeof(st), "connected (uses about %u KB of memory)", kb);
          else    snprintf(st, sizeof(st), "connected"); }
    else                           snprintf(st, sizeof(st), "trying to connect...");
    if (!s_viewer_signed_in) {
        return appendf(buf, cap, off,
            "<div class=\"card\"><h2>MQTT (Home Assistant)</h2>"
            "<p class=\"muted\">%s. Sign in to see or change it.</p></div>", c.enabled ? "On" : "Off");
    }
    char ehost[MQTT_HA_HOST_MAX * 6], euser[MQTT_HA_USER_MAX * 6];
    html_escape(c.host, ehost, sizeof(ehost));
    html_escape(c.user, euser, sizeof(euser));
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>MQTT (Home Assistant)</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Current</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/mqtt\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> Enabled</label>"
        "<label>Broker <input type=\"text\" name=\"host\" value=\"%s\" maxlength=\"%d\" "
        "placeholder=\"homeassistant.local  or  192.168.1.5:1883\"></label>"
        "<label>User <input type=\"text\" name=\"user\" value=\"%s\" maxlength=\"%d\" autocomplete=\"off\"></label>"
        "<label>Password <input type=\"password\" name=\"pass\" maxlength=\"%d\" autocomplete=\"new-password\" "
        "placeholder=\"%s\"></label>"
        "<label><input type=\"checkbox\" name=\"rq\" value=\"1\"%s> Ring buttons stay silent during quiet hours</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>", st, c.enabled ? " checked" : "", ehost, MQTT_HA_HOST_MAX - 1, euser,
        MQTT_HA_USER_MAX - 1, MQTT_HA_PASS_MAX - 1, c.pass[0] ? "(unchanged)" : "",
        c.ring_quiet ? " checked" : "");
    off = append_hint(buf, cap, off,
        "Makes the board show up in Home Assistant by itself, with a sensor and a Ring button "
        "per line, an event for each dial code, and a button for each pin output. Untick to turn "
        "it off and free the memory.",
        "Needs an MQTT broker (Home Assistant's Mosquitto add-on). Plain mqtt:// only, port 1883 "
        "unless you add :port. Anyone who can publish to the broker can ring the phone and fire "
        "your pin outputs, so give the broker a password. Experimental: see docs/home-assistant.md.");
    return appendf(buf, cap, off, "</div>");
}

/* Where "Get the translation" fetches a language's dictionary: the main branch, so a corrected
 * translation reaches boards without a firmware release. The browser fetches it and hands it to the
 * board (POST /media/i18n_<lang>.json), gzipped first where the browser can. */
#define I18N_BASE_URL "https://raw.githubusercontent.com/InaccurateLabs/Analog-Redial/main/firmware/assets/i18n/"

static const char LANG_CARD_JS[] =
    "<script>(function(){var $=function(i){return document.getElementById(i);},m=$('lgmsg'),vo=false;"
    "function say(t){m.textContent=t;}"
    "function put(code,bl){say('Saving it on the board...');"
    "return bl.slice(0,2).arrayBuffer().then(function(h){var b=new Uint8Array(h);"
    "if((b[0]==0x1f&&b[1]==0x8b)||!window.CompressionStream)return bl;"
    "return new Response(bl.stream().pipeThrough(new CompressionStream('gzip'))).blob();})"
    ".then(function(z){return fetch('/media/i18n_'+code+'.json',{method:'POST',body:z});})"
    ".then(function(r){if(!r.ok)throw new Error(r.status==401?'sign in first':'the board refused it ('+r.status+')');"
    "return fetch('/language_set',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'lang='+code+(vo?'&voice=1':'')});})"
    ".then(function(){if(!vo){say('Done.');location.reload();return;}"
    /* The board pauses its pages while the voice pack downloads: stay here, say so, and reload when it is done. */
    "say('Translation saved. Now downloading the voice pack: this takes 2 to 3 minutes, and the pages of the board "
    "pause meanwhile. Leave this page open: it reloads when the download is done.');"
    "var n=0,t=setInterval(function(){n++;fetch('/api/weather',{cache:'no-store'}).then(function(r){return r.json();})"
    ".then(function(j){if(j.pack!=2&&n>2){clearInterval(t);location.reload();}}).catch(function(){});},5000);});}"
    "function check(t){var j=JSON.parse(t);if(!j||typeof(j.strings||j)!='object')throw new Error('not a translation file');}"
    "$('lgget').onclick=function(){var code=$('lgsel').value;"
    "if(code=='en'){say('English is built in.');return;}"
    "vo=rdVoice($('lgsel'));"
    "say('Fetching it from GitHub...');"
    "fetch('" I18N_BASE_URL "'+code+'.json',{cache:'no-store'}).then(function(r){"
    "if(r.status==404)throw new Error('there is no translation for this language yet');"
    "if(!r.ok)throw new Error('GitHub answered '+r.status);return r.blob();})"
    ".then(function(bl){return bl.text().then(function(t){check(t);return put(code,bl);});})"
    ".catch(function(e){say('Failed: '+e.message);});};"
    "$('lgfile').onchange=function(){var f=this.files[0],code=$('lgsel').value;if(!f)return;"
    "if(code=='en'){say('Pick the language the file is for first.');return;}"
    "f.slice(0,2).arrayBuffer().then(function(h){var b=new Uint8Array(h);"
    "if(b[0]==0x1f&&b[1]==0x8b)return put(code,f);return f.text().then(function(t){check(t);return put(code,f);});})"
    ".catch(function(e){say('Failed: '+e.message);});};"
    /* Sent here by the header menu for a language that isn't on the board: fetch it straight away. */
    "var g=/[?&]get=([a-z][a-z])(&|$)/.exec(location.search);"
    "if(g){$('lgsel').value=g[1];history.replaceState(null,'','/settings?tab=general#language');"
    "if($('lgsel').value==g[1])$('lgget').click();}"
    "var d=$('lgdbg');try{d.checked=localStorage.getItem('trdebug')=='1';}catch(e){}"
    "d.onchange=function(){try{if(d.checked)localStorage.setItem('trdebug','1');else{localStorage.removeItem('trdebug');"
    "localStorage.removeItem('trmiss');}}catch(e){}location.reload();};"
    "})();</script>";

/* Settings -> General -> Language: choose the pages' language and put its translation on the board. */
static int append_language_card(char *buf, size_t cap, int off)
{
    char cur[8];
    board_language_get(cur, sizeof(cur));
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"language\"><h2>Language</h2>"
        "<form method=\"POST\" action=\"/language_set\" class=\"settings-form\" "
        "onsubmit=\"this.voice.value=rdVoice(this.lang)?'1':''\"><input type=\"hidden\" name=\"voice\">"
        "<label>Language of these pages <select name=\"lang\" id=\"lgsel\" data-vp=\"%s\" data-notr>", voice_pack_lang());
    for (size_t i = 0; i < UI_LANGUAGES_N; i++) {
        bool here = ui_language_available(UI_LANGUAGES[i].code), sel = strcmp(UI_LANGUAGES[i].code, cur) == 0;
        if (!UI_LANGUAGES[i].ready && !here && !sel) continue;   /* no translation to get yet */
        off = appendf(buf, cap, off, "<option value=\"%s\"%s>%s %s%s</option>", UI_LANGUAGES[i].code,
                      sel ? " selected" : "", UI_LANGUAGES[i].flag, UI_LANGUAGES[i].name,
                      here ? "" : " (not on this board yet)");
    }
    off = appendf(buf, cap, off,
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button>"
        "<button type=\"button\" id=\"lgget\" title=\"Fetches this language's translation from the project "
        "on GitHub, saves it on the board and switches to it. Use it again later to get corrections\">"
        "Get the translation</button></div></form>"
        "<p class=\"hint\" id=\"lgmsg\" data-notr></p>"
        "<details><summary>For translators</summary>"
        "<label>Try a translation file from this computer <input type=\"file\" id=\"lgfile\" accept=\".json,.gz\"></label>"
        "<label><input type=\"checkbox\" id=\"lgdbg\"> List the texts that have no translation while I browse</label>"
        "</details>");
    off = append_hint(buf, cap, off,
        "The pages are translated in your browser, from a file kept on the board.",
        "Get the translation fetches the file for the chosen language from the project on GitHub. "
        "Text with no translation yet stays English. The language also picks the dial tone region "
        "(Settings, Phone) unless that is set by hand. Changing the language offers to download its voice pack too, which speaks the weather, the clock and the built-in messages; later, Download again on the Weather report card (Settings, Timer, alarm & weather) does the same. "
        "Found a mistake? Corrections are welcome: see Translating in the project's documentation.");
    off = appendf(buf, cap, off, "%s</div>", LANG_CARD_JS);
    return off;
}

static int append_general_tab(char *buf, size_t cap, int off)
{
    char raw_name[40], name[40 * 6], host[80];
    wifi_live_name(raw_name, sizeof(raw_name));
    html_escape(raw_name, name, sizeof(name));
    wifi_live_hostname(host, sizeof(host));
    /* This hint's translated text still carries a %s (for the hostname) --
     * render it into its own buffer first, since it can't be both "the
     * format string" and "one argument of the outer format string" in the
     * same snprintf call. Same two-step pattern used for every other hint
     * below that has a placeholder of its own. */
    char boardname_hint[400];
    snprintf(boardname_hint, sizeof(boardname_hint),
        i18n_str("general.boardname.hint",
                 "Labels this board in the UI and logs when you run several on one network. "
                 "Also sets the mDNS address: reachable as <code>%s.local</code>. Hardware type "
                 "and serial are on the <a href=\"/settings?tab=hardware\">Hardware</a> tab."),
        host);
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/board_name\" class=\"settings-form\">"
        "<label>%s <input name=\"name\" value=\"%s\" maxlength=\"31\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>"
        "<p class=\"hint\">%s</p>"
        "</div>",
        i18n_str("general.boardname.title", "Board name"),
        i18n_str("general.boardname.label", "Name"), name,
        i18n_str("general.boardname.button", "Save name"),
        boardname_hint);

    char ssid[33];
    strncpy(ssid, wifi_get_ssid(), sizeof(ssid) - 1);
    ssid[sizeof(ssid) - 1] = '\0';
    char ssid_esc[sizeof(ssid) * 6]; /* SSIDs may legitimately contain & < " ' */
    html_escape(ssid, ssid_esc, sizeof(ssid_esc));

    /* Saved networks: the board joins whichever of these is strongest, so
     * taking it somewhere else works once that network has been saved. */
    char saved_rows[1400] = "";
    {
        wifi_known_net_t known[WIFI_MAX_NETWORKS];
        int nk = wifi_known_list(known, WIFI_MAX_NETWORKS);
        int o = 0;
        for (int i = 0; i < nk && o < (int)sizeof(saved_rows) - 280; i++) {
            char esc[66];
            html_escape(known[i].ssid, esc, sizeof(esc));
            bool active = strcmp(known[i].ssid, ssid) == 0;
            o += snprintf(saved_rows + o, sizeof(saved_rows) - o,
                "<tr><td><span class=\"v\">%s</span>%s%s</td><td>%s</td><td>"
                "<form method=\"POST\" action=\"/wifi_forget\" style=\"display:inline\">"
                "<input type=\"hidden\" name=\"ssid\" value=\"%s\">"
                "<button type=\"submit\">%s</button></form></td></tr>",
                esc, active ? " \xe2\x97\x8f" : "",
                known[i].bad_password
                    ? " <span class=\"pill off\">password refused — pick it above and enter it again</span>"
                    : "",
                known[i].has_password ? "\xf0\x9f\x94\x92" : "\xe2\x80\x94",
                esc, i18n_str("general.wifi.forget", "Forget"));
        }
        if (nk == 0)
            snprintf(saved_rows, sizeof(saved_rows), "<tr><td colspan=\"3\">%s</td></tr>",
                     i18n_str("general.wifi.none_saved", "No networks saved yet."));
    }
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/wifi_set\" class=\"settings-form\">"
        "<label>%s"
        "<select id=\"ssid_select\" name=\"ssid\" data-current=\"%s\" required "
        "onchange=\"wifiSelectChange()\">"
        "<option value=\"\">%s\xe2\x80\xa6</option>"
        "</select></label>"
        "<div id=\"ssid_manual_row\" style=\"display:none\"><label>%s "
        "<input id=\"ssid_manual\" placeholder=\"%s\" autocomplete=\"off\"></label></div>"
        "<p class=\"hint\"><a href=\"#\" onclick=\"wifiRescan();return false;\">%s</a></p>"
        "<noscript><label>%s <input name=\"ssid\" value=\"%s\" required></label></noscript>"
        "<label>%s <input type=\"password\" name=\"password\" "
        "placeholder=\"%s\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>"
        "<h3 class=\"sub\">%s</h3>"
        "<table class=\"mini\"><tr><th>%s</th><th></th><th></th></tr>%s</table>"
        "<p class=\"hint\">%s</p>"
        "<p class=\"hint\">%s</p>"
        "<script>%s</script>"
        "</div>",
        i18n_str("general.wifi.title", "WiFi"),
        i18n_str("general.wifi.current", "Current"),
        ssid[0] ? ssid_esc : i18n_str("status.system.not_configured", "(not configured)"),
        i18n_str("general.wifi.ssid_label", "SSID"), ssid_esc,
        i18n_str("general.wifi.scanning", "Scanning for nearby networks"),
        i18n_str("general.wifi.ssid_label", "SSID"),
        i18n_str("general.wifi.enter_network", "Enter network name"),
        i18n_str("general.wifi.rescan", "Scan for Wi-Fi networks"),
        i18n_str("general.wifi.ssid_label", "SSID"), ssid_esc,
        i18n_str("general.wifi.password_label", "Password"),
        i18n_str("general.wifi.password_placeholder", "leave blank for an open network"),
        i18n_str("general.wifi.button", "Connect"),
        i18n_str("general.wifi.saved_title", "Saved networks"),
        i18n_str("general.wifi.saved_col", "Network"), saved_rows,
        i18n_str("general.wifi.saved_hint",
                 "Up to 5 are kept, and the board joins the strongest one it can hear. "
                 "&#9679; marks the one in use."),
        i18n_str("general.wifi.hint",
                 "The board reconnects straight away; no restart needed."),
        WIFI_SCAN_JS);

    /* Stay on one access point (wifi.h). */
    {
        uint8_t cur[6], lock[6], ch = 0;
        int8_t rssi = 0;
        char lock_ssid[33] = "";
        bool on_ap = wifi_current_ap(cur, &ch, &rssi);
        bool locked = wifi_ap_lock_get(lock, lock_ssid, sizeof(lock_ssid));
        char now_s[64] = "not connected", lock_s[96] = "";
        if (on_ap) snprintf(now_s, sizeof(now_s), "%02x:%02x:%02x:%02x:%02x:%02x, channel %u, %d dBm",
                            cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], ch, rssi);
        if (locked) {
            char e[33 * 6];
            html_escape(lock_ssid, e, sizeof(e));
            snprintf(lock_s, sizeof(lock_s), "%02x:%02x:%02x:%02x:%02x:%02x (%.40s)%s",
                     lock[0], lock[1], lock[2], lock[3], lock[4], lock[5], e,
                     on_ap && memcmp(cur, lock, 6) ? ": not the one in use now" : "");
        }
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>Stay on this access point</h2>"
            "<div class=\"statusrow\"><span class=\"label\">Access point now</span><span class=\"v\">%s</span></div>"
            "%s%s%s"
            "<form method=\"POST\" action=\"/wifi_ap_lock\" class=\"settings-form\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s%s> Stay on the access point "
            "in use now</label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>"
            "<p class=\"hint\">For a mesh, or a router with an extender: stops the board switching between "
            "access points, which drops a call for a few seconds each time." HINT_FOLD
            "Tick this while the board is on the access point you want (the closest, usually). If that "
            "one stops answering, the board joins another with the same name after two tries, and goes "
            "back to the chosen one the next time it reconnects. Untick it before moving the board to "
            "another room." HINT_FOLD_END "</p></div>",
            now_s,
            locked ? "<div class=\"statusrow\"><span class=\"label\">Staying on</span><span>" : "",
            lock_s, locked ? "</span></div>" : "",
            locked ? " checked" : "", on_ap || locked ? "" : " disabled");
    }

    /* Timezone folded into this card as a curated dropdown (UI_TIMEZONES)
     * instead of its own separate card with a freeform POSIX TZ string --
     * it exists only to feed this window's start/end interpretation, so
     * it doesn't need to live apart from it. A zone not in the list is
     * still reachable via POST /timezone_set (tz=<any POSIX TZ string>,
     * still a live endpoint) -- same "curated UI, freeform API" split as
     * the language picker. */
    char tz[BOARD_TZ_MAX];
    board_timezone_get(tz, sizeof(tz));
    board_quiet_hours_t qh = board_quiet_hours_get();
    char qh_status[48];
    if (qh.enabled) {
        snprintf(qh_status, sizeof(qh_status), i18n_str("general.quiethours.status_on", "on, %02u:%02u\xe2\x80\x93%02u:%02u"),
                 qh.start_hour, qh.start_min, qh.end_hour, qh.end_min);
    } else {
        snprintf(qh_status, sizeof(qh_status), "%s", i18n_str("general.quiethours.status_off", "off"));
    }
    /* Time zone: a card of its own. It sets every time the board shows (the
     * Recordings "Recorded" column, the activity log) as well as the quiet-hours
     * window, so it doesn't belong inside Quiet hours. Detected zone offered
     * here; the same detection also applies once, on its own, the first time a
     * browser opens any page while no zone has ever been chosen (see
     * timezone_auto_handler()). */
    {
        time_t now_t = time(NULL);
        struct tm lt;
        char now_s[48];
        localtime_r(&now_t, &lt);
        if (lt.tm_year + 1900 >= 2024) strftime(now_s, sizeof(now_s), "%Y-%m-%d %H:%M %Z", &lt);
        else snprintf(now_s, sizeof(now_s), "%s", "clock not set yet");
        const char *zone_label = NULL;
        for (size_t i = 0; i < UI_TIMEZONES_N; i++) {
            if (strcmp(UI_TIMEZONES[i].tz, tz) == 0) { zone_label = UI_TIMEZONES[i].label; break; }
        }
        bool chosen = board_timezone_is_chosen();
        char tz_esc[BOARD_TZ_MAX * 6];
        html_escape(tz, tz_esc, sizeof(tz_esc));
        off = appendf(buf, cap, off,
            "<div class=\"card\" id=\"timezone\"><h2>%s</h2>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
            "<form method=\"POST\" action=\"/timezone_set\" class=\"settings-form\">"
            "<label>%s <select id=\"tz_select\" name=\"tz\">",
            i18n_str("general.timezone.title", "Time zone"),
            i18n_str("general.timezone.now", "Time on the board"), now_s,
            i18n_str("general.timezone.label", "Zone"));
        if (!zone_label) {
            /* A custom POSIX string set over the API/console: keep it selectable so
             * saving this form doesn't silently replace it. */
            off = appendf(buf, cap, off, "<option value=\"%s\" selected>Custom: %s</option>", tz_esc, tz_esc);
        }
        for (size_t i = 0; i < UI_TIMEZONES_N; i++) {
            off = appendf(buf, cap, off,
                "<option value=\"%s\"%s data-iana=\"%s\">%s</option>",
                UI_TIMEZONES[i].tz, strcmp(UI_TIMEZONES[i].tz, tz) == 0 ? " selected" : "",
                UI_TIMEZONES[i].iana, UI_TIMEZONES[i].label);
        }
        off = appendf(buf, cap, off,
            "</select><span id=\"tzsuggest\" class=\"hint\"></span></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form><p class=\"hint\">%s%s</p>",
            i18n_str("general.button.save", "Save"),
            chosen ? "" : "No zone has been chosen yet, so times show in UTC. ",
            i18n_str("general.timezone.hint",
                     "Used for the times shown on these pages and for quiet hours." HINT_FOLD
                     "Recording <i>file names</i> stay in UTC, so they sort correctly and don't "
                     "shift if you move. The network gives the board only UTC, so it asks your "
                     "browser for the zone." HINT_FOLD_END));
        off = appendf(buf, cap, off,
            "<script>(function(){try{"
            "var want=Intl.DateTimeFormat().resolvedOptions().timeZone;"
            "var sel=document.getElementById('tz_select'),out=document.getElementById('tzsuggest');"
            "if(!want||!sel||!out)return;var hit=null;"
            "for(var i=0;i<sel.options.length;i++){"
            "var l=(sel.options[i].dataset.iana||'').split(',');"
            "if(l.indexOf(want)>=0){hit=sel.options[i];break;}}"
            "if(!hit||hit.selected)return;"
            "out.innerHTML=' Your browser says <b>'+want+'</b>. <a href=\"#\" id=\"tzuse\">Use '+hit.text+'</a>';"
            "document.getElementById('tzuse').onclick=function(e){"
            "e.preventDefault();hit.selected=true;out.textContent=' Set below \u2014 press Save.';};"
            "}catch(e){}})();</script></div>");
    }

    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/quiet_hours\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
        "<label>%s <input type=\"time\" name=\"start\" value=\"%02u:%02u\" required></label>"
        "<label>%s <input type=\"time\" name=\"end\" value=\"%02u:%02u\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("general.quiethours.title", "Quiet hours"),
        i18n_str("general.current", "Current"), qh_status,
        qh.enabled ? " checked" : "", i18n_str("general.quiethours.enabled", "Enabled"),
        i18n_str("general.quiethours.start_label", "Start"), qh.start_hour, qh.start_min,
        i18n_str("general.quiethours.end_label", "End"), qh.end_hour, qh.end_min,
        i18n_str("general.button.save", "Save"));
    off = append_hint(buf, cap, off,
        i18n_str("general.quiethours.hint_lead",
                 "Nothing rings during this window."),
        i18n_str("general.quiethours.hint_detail",
                 "Incoming calls go to the answering machine if it's on (otherwise the caller "
                 "hears ringing and nobody answers). Timers and alarms stay silent: lift the "
                 "handset to hear them, or let alarms ring anyway on the Alarm card. Bluetooth "
                 "calls ring only on your mobile. "
                 "Old mechanical ringers are loud, and not everyone wants one going off at "
                 "2 a.m. This window uses the Time zone set in the card above. "
                 "Start later than end (e.g. 21:00-07:00) means "
                 "the window wraps past midnight. Takes effect right away, no reboot. The "
                 "ring test and Home Assistant ring buttons can still ring (see the Home "
                 "Assistant card)."));
    off = appendf(buf, cap, off, "</div>");
    off = append_setup_password_card(buf, cap, off);
    off = append_web_password_card(buf, cap, off);
    return append_language_card(buf, cap, off);
}


/* Everything about how a call sounds/behaves on the phone itself, one tab:
 * answering machine, off-hook alert, echo cancellation, digit readback
 * (the last one moved from General), speaker volume -- in that order, the
 * three not from General (answering machine, echo cancellation, speaker
 * volume) moved from Hardware, which now covers only physical board
 * identity/stats and firmware/reset -- not line behavior. */
#define SPK_MIN 12   /* slider range, in codec steps (see the speaker card) */
#define SPK_MAX 33

static int append_prov_result(char *buf, size_t cap, int off, const char *id, bool ok, const char *msg);

/* ---- Update spoken audio ----
 * Every text-to-speech file on the board -- the tracked prompts (operator,
 * record prompt, greeting), and in English the Jenny message and the spoken
 * digits -- remade on the provisioner's TTS server, but only where the file's
 * own tag (redial-tts voice=... text=..., written by the server) doesn't match
 * the server's current voice and the current text. Runs in its own task: a
 * full first pass is a couple of dozen renders. */
static void expand_prompt_vars(const char *in, char *out, size_t len);

/* When the pass last finished (seconds since 1970), kept in flash; 0 = never. */
static int64_t regen_last_get(void)
{
    nvs_handle_t h;
    int64_t t = 0;
    if (nvs_open("ttsregen", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i64(h, "last", &t);
        nvs_close(h);
    }
    return t;
}

static void regen_last_set(int64_t t)
{
    nvs_handle_t h;
    if (nvs_open("ttsregen", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i64(h, "last", t);
        nvs_commit(h);
        nvs_close(h);
    }
}

typedef struct {
    char name[PROMPT_NAME_MAX];
    char text[PROMPT_TEXT_MAX + 64];
    bool tracked;   /* a prompts.c entry: mark it generated afterwards */
} regen_item_t;

static volatile bool s_regen_running;
static volatile bool s_regen_cancel;   /* Cancel pressed: stop after the clip in hand */
static bool s_regen_ran;
static int  s_regen_total, s_regen_done, s_regen_made, s_regen_skipped, s_regen_failed;
static char s_regen_now[PROMPT_NAME_MAX];
static char s_regen_err[VOIP_PROV_MSG_LEN + PROMPT_NAME_MAX + 4];

static const char *const REGEN_DIGITS[] = {
    "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
};
/* What 211's prompt says by default: the text shown in its box, the one the
 * shipped clip speaks and the one "Update spoken audio" makes. */
#define RECORD_PROMPT_TEXT "Record your message after the beep, then hang up."

/* The alarm's question: also what "Update spoken audio" makes it say. */
#define ALARM_PROMPT_TEXT "What time should the alarm ring? Dial four digits: the hour, then the minutes, on a 24 hour clock."

/* The operator prompt's default (dial 0), shown in its box and spoken by the
 * shipped clips: a two-line board also mentions 321. */
static const char *operator_default_text(void)
{
    return board_hw_config_get().num_lines >= 2
        ? i18n_str("operator.default_prompt_2line",
                   "Operator. To call the other phone, dial 3-2-1. To leave a message, dial 2-1-1. "
                   "Or dial 8-5-2 for a timer. For other features and settings, refer to {{boardname}} dot local.")
        : i18n_str("operator.default_prompt",
                   "Operator. To leave a message, dial 2-1-1. Or dial 8-5-2 for a timer. "
                   "For other features and settings, refer to {{boardname}} dot local.");
}

#define REGEN_JENNY_TEXT "If you're trying to reach Jenny, she's not home right now. Please call back later."

/* True if the stored file (storage or bundled) carries exactly this tag. */
static bool regen_tag_matches(const char *name, const char *want)
{
    storage_reader_t r;
    if (storage_read_open(name, &r) != ESP_OK) return false;
    char head[384];
    size_t n = storage_read_chunk(&r, head, sizeof(head));
    size_t size = storage_read_size(&r);
    storage_read_close(&r);
    /* A download cut short by a restart leaves the start of the file, tag and all: the RIFF
     * header still gives the full size, so a shorter file isn't current. */
    if (n < 8 || memcmp(head, "RIFF", 4) != 0 ||
        size != ((size_t)(uint8_t)head[4] | (size_t)(uint8_t)head[5] << 8 |
                 (size_t)(uint8_t)head[6] << 16 | (size_t)(uint8_t)head[7] << 24) + 8) return false;
    size_t wl = strlen(want);
    for (size_t i = 0; i + wl < n; i++) {
        if (memcmp(head + i, want, wl) == 0 && head[i + wl] == '\0') return true;
    }
    return false;
}

static void regen_add(regen_item_t *it, int *n, int max, const char *name, const char *text, bool tracked)
{
    for (int i = 0; i < *n; i++) if (strcmp(it[i].name, name) == 0) return;
    if (*n >= max || !text[0]) return;
    snprintf(it[*n].name, sizeof(it[*n].name), "%s", name);
    snprintf(it[*n].text, sizeof(it[*n].text), "%s", text);
    it[*n].tracked = tracked;
    (*n)++;
}

static int regen_build(regen_item_t *it, int max)
{
    int n = 0;
    size_t pc = prompts_count();
    prompt_entry_t *list = malloc((pc ? pc : 1) * sizeof(prompt_entry_t));
    size_t np = list ? prompts_list(list, pc) : 0;
    char expanded[PROMPT_TEXT_MAX + 64];
    for (size_t i = 0; i < np; i++) {
        if (!is_wav_name(list[i].name) || !list[i].text[0]) continue;
        /* A text from before the language changed, whose message the voice pack now speaks: read by the new
         * language's voice it would come out wrong and replace the pack's. An edited text is made. */
        if (weather_pack_speaks(list[i].name) && !prompts_text_pending(&list[i])) continue;
        expand_prompt_vars(list[i].text, expanded, sizeof(expanded));
        regen_add(it, &n, max, list[i].name, expanded, true);
    }
    free(list);
    char lang[8];
    board_language_get(lang, sizeof(lang));
    /* In another language the built-in texts below would be English read by that language's voice:
     * those prompts come from the voice pack instead, and only texts the user wrote are made. */
    if (strcmp(lang, "en") != 0) return n;
    /* Prompts never edited still play the built-in default: make it in the server's voice. */
    expand_prompt_vars(operator_default_text(), expanded, sizeof(expanded));
    regen_add(it, &n, max, "operator.wav", expanded, false);
    regen_add(it, &n, max, RECORD_PROMPT_NAME, RECORD_PROMPT_TEXT, false);
    regen_add(it, &n, max, TIMER_PROMPT_NAME, "How many minutes for the timer?", false);
    regen_add(it, &n, max, TIMER_DONE_NAME, "Your timer is done.", false);
    regen_add(it, &n, max, ALARM_PROMPT_NAME, ALARM_PROMPT_TEXT, false);
    regen_add(it, &n, max, ALARM_DONE_NAME, "This is your alarm.", false);
    regen_add(it, &n, max, AM_DEFAULT_GREETING_NAME, "Leave a message after the beep.", false);
    regen_add(it, &n, max, WRONG_NUMBER_CLIP, WRONG_NUMBER_DEFAULT_TEXT, false);
    regen_add(it, &n, max, WIFI_SETUP_CLIP, "Wi-Fi setup. The phone is restarting as its own Wi-Fi network. "
              "Join it from a phone or computer, then open 192 dot 168 dot 4 dot 1 in a browser.", false);

    {
        regen_add(it, &n, max, "jenny.wav", REGEN_JENNY_TEXT, false);
        char name[12];
        for (int d = 0; d < 10; d++) {
            snprintf(name, sizeof(name), "%d.wav", d);
            regen_add(it, &n, max, name, REGEN_DIGITS[d], false);
        }
        regen_add(it, &n, max, "point.wav", "point", false);
    }
    return n;
}

/* The pass's list, packed while it runs: per item a 'T' (tracked) or 'F', the name and the
 * text, each NUL-terminated; a NUL ends it. About 2-3 KB, against 12 KB for the build array,
 * which is freed before the first download. */
static char *regen_pack(const regen_item_t *it, int n)
{
    size_t len = 1;
    for (int i = 0; i < n; i++) len += 1 + strlen(it[i].name) + 1 + strlen(it[i].text) + 1;
    char *p = malloc(len), *o = p;
    if (!p) return NULL;
    for (int i = 0; i < n; i++) {
        *o++ = it[i].tracked ? 'T' : 'F';
        o += sprintf(o, "%s", it[i].name) + 1;
        o += sprintf(o, "%s", it[i].text) + 1;
    }
    *o = '\0';
    return p;
}

static void regen_task(void *arg)
{
    char *pack = arg;
    char msg[VOIP_PROV_MSG_LEN];
    mem_job_begin();   /* the whole pass: its dips aren't a low-memory warning */
    /* Learns the server's voice (and that it offers TTS at all). */
    if (voip_prov_tts_probe(msg, sizeof(msg)) != ESP_OK || voip_prov_tts_state() != 1 ||
        !voip_prov_tts_voice()[0]) {
        snprintf(s_regen_err, sizeof(s_regen_err), "%s",
                 voip_prov_tts_state() == 0 ? "This provisioner doesn't offer text-to-speech"
                 : voip_prov_tts_state() == 1 ? "The server's text-to-speech is too old to report its "
                                                "voice: re-run its install.sh --with-tts"
                 : msg);
        s_regen_failed = s_regen_total;
        s_regen_done = s_regen_total;
    }
    int in_a_row = 0;
    const char *p = pack;
    for (int i = 0; s_regen_done < s_regen_total && i < s_regen_total && *p; i++) {
        bool tracked = *p++ == 'T';
        const char *name = p;  p += strlen(p) + 1;
        const char *text = p;  p += strlen(p) + 1;
        snprintf(s_regen_now, sizeof(s_regen_now), "%s", name);
        char tag[96];
        voip_prov_tts_tag(voip_prov_tts_voice(), text, tag, sizeof(tag));
        esp_err_t e = ESP_OK;
        bool regen_tag_matches_last = regen_tag_matches(name, tag);
        if (regen_tag_matches_last) {
            s_regen_skipped++;
        } else if ((e = voip_prov_tts(text, name, msg, sizeof(msg))) == ESP_OK ||
                   /* A download cut short is nearly always memory for a moment: once more. */
                   (vTaskDelay(pdMS_TO_TICKS(2000)), (e = voip_prov_tts(text, name, msg, sizeof(msg)))) == ESP_OK) {
            s_regen_made++;
            in_a_row = 0;
            if (tracked) prompts_mark_generated(name);
        } else {
            s_regen_failed++;
            snprintf(s_regen_err, sizeof(s_regen_err), "%s: %s", name, msg);
            if (++in_a_row >= 3) {   /* the server is down or over quota: stop */
                s_regen_failed += s_regen_total - s_regen_done - 1;
                s_regen_done = s_regen_total;
                break;
            }
        }
        s_regen_done++;
        g_webui_progress++;
        if (s_regen_cancel) {
            snprintf(s_regen_err, sizeof(s_regen_err), "Cancelled after %d of %d", s_regen_done, s_regen_total);
            break;
        }
        if (e != ESP_OK || !regen_tag_matches_last) vTaskDelay(pdMS_TO_TICKS(100));
    }
    activity_log("Spoken audio: %d updated, %d already current, %d failed",
                 s_regen_made, s_regen_skipped, s_regen_failed);
    regen_last_set((int64_t)time(NULL));
    s_regen_now[0] = '\0';
    free(pack);
    mem_job_end();
    s_regen_running = false;
    vTaskDelete(NULL);
}

static bool network_call_up(void);

/* GET /api/storage_backup -- everything in internal storage as one download (storage.h: backup format). The
 * file name carries the board's name and the date. Streams in 2 KB pieces: nothing is held in memory. */
static bool backup_sink(const void *data, size_t len, void *ctx)
{
    httpd_req_t *req = ctx;
    g_webui_progress++;
    return httpd_resp_send_chunk(req, data, (ssize_t)len) == ESP_OK;
}

static esp_err_t storage_backup_handler(httpd_req_t *req)
{
    if (!require_signed_in(req)) return ESP_OK;
    char name[32], fn[96];
    board_name_get(name, sizeof(name));
    for (char *p = name; *p; p++) if (!isalnum((unsigned char)*p)) *p = '-';
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    snprintf(fn, sizeof(fn), "attachment; filename=\"redial-%s-%04d%02d%02d.arbk\"", name,
             lt.tm_year + 1900 < 2024 ? 0 : lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", fn);
    esp_err_t e = storage_backup_stream(backup_sink, req);
    httpd_resp_send_chunk(req, NULL, 0);
    ESP_LOGI(TAG, "storage backup sent: %s", esp_err_to_name(e));
    return ESP_OK;
}

/* POST /storage_restore -- the body is a backup file (storage.h). Every phone must be idle: it writes flash. */
/* Storage jobs (restore, format, flash timing) wait for a quiet phone. A line left off hook and sounding its
 * off-hook tone (a bench line, or a handset someone forgot) is not a call, so it doesn't count. */
static bool storage_line_busy(int l)
{
    tel_state_t st = telephony_state(l);
    return st != TEL_IDLE && st != TEL_OFFHOOK_ALERT;
}

static esp_err_t storage_restore_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    for (int l = 0; l < AUDIO_NUM_LINES; l++)
        if (storage_line_busy(l)) return httpd_resp_sendstr(req, "refused: a phone is in use\n");
    storage_restore_t *r = malloc(sizeof(*r));
    uint8_t *buf = malloc(2048);
    if (!r || !buf) { free(r); free(buf); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory"); }
    storage_restore_init(r);
    size_t left = req->content_len;
    esp_err_t pe = ESP_OK;
    while (left > 0 && pe == ESP_OK) {
        int n = httpd_req_recv(req, (char *)buf, left < 2048 ? left : 2048);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { pe = ESP_FAIL; break; }
        g_webui_progress++;
        left -= (size_t)n;
        pe = storage_restore_feed(r, buf, (size_t)n);
    }
    esp_err_t fe = storage_restore_finish(r);
    char line[120];
    snprintf(line, sizeof(line), "%s: %d file(s), %u KB restored%s\n",
             (pe == ESP_OK && fe == ESP_OK) ? "restored" : "stopped", r->files, (unsigned)(r->bytes / 1024),
             pe == ESP_ERR_INVALID_RESPONSE ? " (this isn't a backup file)" : (r->failed ? " (some files failed)" : ""));
    ESP_LOGW(TAG, "%s", line);
    free(r);
    free(buf);
    return httpd_resp_sendstr(req, line);
}

/* POST /storage_format (confirm=FORMAT) -- erases the internal file system and starts it empty: SPIFFS can end
 * up writing 10-20 times slower after much churn, and this is the cure. Every stored clip and recording goes;
 * settings stay. Refused unless every phone is idle. */
static esp_err_t storage_format_handler(httpd_req_t *req)
{
    if (!destructive_confirmed(req, "FORMAT")) return ESP_OK;
    char line[96];
    httpd_resp_set_type(req, "text/plain");
    for (int l = 0; l < AUDIO_NUM_LINES; l++)
        if (storage_line_busy(l)) return httpd_resp_sendstr(req, "refused: a phone is in use\n");
    int64_t t0 = esp_timer_get_time();
    s_long_job_until_us = t0 + LONG_JOB_MAX_US;
    esp_err_t e = storage_format_internal();
    s_long_job_until_us = 0;
    snprintf(line, sizeof(line), "storage format: %s in %.1f s\n", esp_err_to_name(e), (esp_timer_get_time() - t0) / 1e6);
    ESP_LOGW(TAG, "%s", line);
    if (httpd_req_get_hdr_value_len(req, "Referer") > 0) return redirect_to(req, "/settings?tab=storage");   /* the page's form */
    return httpd_resp_sendstr(req, line);
}

/* POST /flashbench -- times this board's flash (see flashbench.h) and answers with one line of text.
 * Refused unless every line is on-hook and idle: erasing flash stops the Wi-Fi and the audio for a moment. */
static esp_err_t flashbench_handler(httpd_req_t *req)
{
    char line[180];
    bool idle = true;
    for (int l = 0; l < AUDIO_NUM_LINES; l++) if (storage_line_busy(l)) idle = false;
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!idle || network_call_up()) return httpd_resp_sendstr(req, "refused: a phone is in use\n");
    char body[16] = "";
    int blen = recv_all(req, body, sizeof(body) - 1);
    if (blen > 0 && strstr(body, "gc=1")) {   /* tidy the file system instead of measuring */
        int64_t t0 = esp_timer_get_time();
        s_long_job_until_us = t0 + LONG_JOB_MAX_US;
        esp_err_t ge = storage_gc(0);
        s_long_job_until_us = 0;
        snprintf(line, sizeof(line), "storage_gc: %s in %.1f s\n", esp_err_to_name(ge), (esp_timer_get_time() - t0) / 1e6);
        return httpd_resp_sendstr(req, line);
    }
    flashbench_result_t r;
    esp_err_t e = flashbench_run(&r);
    if (e == ESP_ERR_NOT_SUPPORTED) return httpd_resp_sendstr(req, "no safe scratch area on this board\n");
    if (e != ESP_OK) { snprintf(line, sizeof(line), "failed: %s\n", esp_err_to_name(e)); return httpd_resp_sendstr(req, line); }
    flashbench_format(&r, line, sizeof(line) - 1);
    strcat(line, "\n");
    return httpd_resp_sendstr(req, line);
}

/* GET /api/tts_regen -- the pass's progress, for the card's in-place updates. */
static esp_err_t tts_regen_status_handler(httpd_req_t *req)
{
    char out[192];
    size_t got, size;
    voip_prov_tts_progress(&got, &size);
    snprintf(out, sizeof(out), "{\"running\":%s,\"at\":%d,\"total\":%d,\"now\":\"%s\",\"done\":%d,"
             "\"made\":%d,\"failed\":%d,\"bytes\":%u,\"size\":%u}",
             s_regen_running ? "true" : "false",
             s_regen_done + 1 > s_regen_total ? s_regen_total : s_regen_done + 1, s_regen_total, s_regen_now,
             s_regen_done, s_regen_made, s_regen_failed, (unsigned)got, (unsigned)size);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, out);
}

/* POST /tts_regen_cancel -- stops the pass after the clip it's on. */
static esp_err_t tts_regen_cancel_handler(httpd_req_t *req)
{
    if (s_regen_running) s_regen_cancel = true;
    return redirect_to(req, "/settings?tab=phone#regen");
}

/* POST /tts_regen -- starts the pass (or does nothing while one is running). */
static esp_err_t tts_regen_handler(httpd_req_t *req)
{
    if (!s_regen_running) {
        regen_item_t *it = calloc(40, sizeof(regen_item_t));
        int n = it ? regen_build(it, 40) : 0;
        char *pack = n ? regen_pack(it, n) : NULL;
        free(it);
        if (!pack) n = 0;
        s_regen_total = n;
        s_regen_done = s_regen_made = s_regen_skipped = s_regen_failed = 0;
        s_regen_cancel = false;
        s_regen_err[0] = '\0';
        s_regen_ran = true;
        s_regen_running = true;
        if (!n || xTaskCreate(regen_task, "tts_regen", 8192, pack, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
            free(pack);
            s_regen_running = false;
            snprintf(s_regen_err, sizeof(s_regen_err), "%s", n ? "Out of memory" : "Nothing to update");
        }
    }
    return redirect_to(req, "/settings?tab=phone#regen");
}

static int append_regen_card(char *buf, size_t cap, int off)
{
    if (!voip_prov_url()[0] || !(voip_prov_has_key() || voip_prov_enrolled()) || voip_prov_tts_state() == 0) {
        /* Say what's missing rather than hiding the card. */
        bool no_tts = voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled());
        return appendf(buf, cap, off,
            "<div class=\"card\" id=\"regen\"><h2>Spoken audio</h2>"
            "<p class=\"hint\">Updating all the spoken audio in one go needs the VoIP provisioner: %s "
            "Until then, new prompt text becomes audio with <code>gen_prompt.py --sync</code>, or by "
            "uploading a WAV.</p></div>",
            no_tts ? "the one this board is set up with doesn't offer text-to-speech (install it with "
                     "<code>install.sh --with-tts</code>)."
                   : "set one up on the Voice over IP tab (its address and your enrollment key), and this "
                     "button appears.");
    }
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"regen\"><h2>Spoken audio</h2>"
        "<p class=\"hint\">Makes every spoken clip on this board in your VoIP server's voice: the "
        "operator message, the record prompt, the greeting, and in English the Jenny message and "
        "the spoken digits. Only clips whose voice or text changed are made again.</p>");
    int64_t last = regen_last_get();
    if (last > 1700000000 && !s_regen_running) {   /* ignore a clock that was never set */
        time_t tt = (time_t)last;
        struct tm tmv;
        localtime_r(&tt, &tmv);
        char when[32];
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tmv);
        off = appendf(buf, cap, off, "<p class=\"hint\">Last run: %s</p>", when);
    }
    if (s_regen_running) {
        /* Updates in place from a small status reply (GET /api/tts_regen) instead of reloading
         * this whole page, which flashed and took memory from the download. The bar counts the
         * clips done plus the share of the one downloading now. */
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Working</span><span id=\"regennow\">%d of %d: %s</span></div>"
            "<p class=\"hint\">This runs on the board by itself: you can leave this page, and it says here when it's done.</p>"
            "<progress id=\"regenbar\" max=\"1000\" value=\"%d\" style=\"width:100%%\"></progress>"
            "<form method=\"POST\" action=\"/tts_regen_cancel\" class=\"settings-form\">"
            "<div class=\"toolbar sub\"><button type=\"submit\" id=\"regencancel\">Cancel</button></div></form>"
            "<script>(function(){var e=document.getElementById('regennow'),b=document.getElementById('regenbar'),l=e.textContent;"
            "function t(){fetch('/api/tts_regen',{cache:'no-store'}).then(function(r){return r.json();}).then(function(j){"
            "if(!j.running){location.reload();return;}"
            "var f=j.size?Math.min(j.bytes/j.size,1):0;l=j.at+' of '+j.total+': '+j.now+"
            "(j.size&&j.bytes<j.size&&j.bytes?' ('+Math.round(j.bytes/1024)+' of '+Math.round(j.size/1024)+' KB)':'')+"
            "(j.made||j.failed?' \\u00b7 '+j.made+' made'+(j.failed?', '+j.failed+' failed':''):'');"
            "e.textContent=l;if(j.total)b.value=Math.round(1000*(j.done+f)/j.total);setTimeout(t,1500);})"
            ".catch(function(){e.textContent=l+' (the board isn\\'t answering; trying again)';setTimeout(t,4000);});}"
            "setTimeout(t,1000);})();</script>",
            s_regen_done + 1 > s_regen_total ? s_regen_total : s_regen_done + 1, s_regen_total, s_regen_now,
            s_regen_total ? 1000 * s_regen_done / s_regen_total : 0);
    } else if (s_regen_ran) {
        char line[96];
        snprintf(line, sizeof(line), "%d updated, %d already current, %d failed",
                 s_regen_made, s_regen_skipped, s_regen_failed);
        off = append_prov_result(buf, cap, off, "regenres", s_regen_failed == 0, line);
        if (s_regen_err[0]) {
            char esc[sizeof(s_regen_err) * 6];
            html_escape(s_regen_err, esc, sizeof(esc));
            off = appendf(buf, cap, off, "<p class=\"hint\">%s</p>", esc);
        }
    }
    return appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/tts_regen\" class=\"settings-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\"%s>Update spoken audio</button></div>"
        "</form></div>", s_regen_running ? " disabled" : "");
}

/* ---- tone preview (Dial tone region card) ----
 * Every tone the phone plays, with what it is for and a button that plays it in the browser (Web Audio,
 * nothing on the phone line). The page carries each region's frequencies and timing, so the table follows
 * the region picker before Save is pressed. Costs no memory on the board: it is page text only. */
static int js_cadence(char *o, size_t n, const tone_cadence_t *c)
{
    int k = snprintf(o, n, "[");
    for (int i = 0; i < c->n_phases && k < (int)n - 8; i++)
        k += snprintf(o + k, n - (size_t)k, "%s%u", i ? "," : "", (unsigned)c->phase_ms[i]);
    if (k < (int)n - 1) k += snprintf(o + k, n - (size_t)k, "]");
    return k;
}

static void js_spec(char *o, size_t n, const tone_spec_t *t)
{
    int k = t->f2 > 0 ? snprintf(o, n, "[[%d,%d],", (int)t->f1, (int)t->f2) : snprintf(o, n, "[[%d],", (int)t->f1);
    if (k < (int)n) k += js_cadence(o + k, n - (size_t)k, &t->cadence);
    if (k < (int)n - 1) snprintf(o + k, n - (size_t)k, "]");
}

static const char TONE_PREVIEW_JS[] =
    "var ac,ns=[],tm,cur,fm=document.getElementById('tonef');"
    "function R(){return T[fm.enabled.checked?F:fm.region.value]||T.us}"
    "function cd(c){var p=[],i;for(i=0;i<c.length;i++)p.push(c[i]/1000+' s '+(i%2?'off':'on'));return p.join(', ')}"
    "function ds(s){return s[0].join(' + ')+' Hz, '+(s[1].length?cd(s[1]):'continuous')}"
    "function up(){var r=R(),k,e;for(k in {d:1,r:1,b:1,o:1}){e=document.getElementById('tn_'+k);if(e)e.textContent=ds(r[k])}"
    "e=document.getElementById('tn_x');if(e)e.textContent=r.d[0].join(' + ')+' Hz, three short pulses, then continuous';"
    "e=document.getElementById('tn_g');if(e)e.textContent=cd(r.g);"
    "e=document.getElementById('tr_w');if(e)e.style.display=r.i?'':'none';stop()}"
    "function stop(){ns.forEach(function(n){try{n.stop()}catch(e){}});ns=[];clearTimeout(tm);"
    "if(cur)cur.textContent='\\u25B6 Play';cur=null}"
    "function tn(fr,t,d,g,to){fr.forEach(function(f){var o=ac.createOscillator(),a=ac.createGain(),v=g/fr.length;"
    "o.frequency.setValueAtTime(f,t);if(to)o.frequency.linearRampToValueAtTime(to,t+d);"
    "a.gain.setValueAtTime(0,t);a.gain.linearRampToValueAtTime(v,t+.004);a.gain.setValueAtTime(v,t+d-.004);"
    "a.gain.linearRampToValueAtTime(0,t+d);o.connect(a);a.connect(ac.destination);o.start(t);o.stop(t+d);ns.push(o)})}"
    "function play(k,b){var was=cur;stop();if(was===b)return;"
    "ac=ac||new(window.AudioContext||window.webkitAudioContext)();ac.resume();"
    "var t=ac.currentTime+.05,r=R(),e=t,i,s,c,x;"
    "if(k=='x'){for(i=0;i<3;i++)tn(r.d[0],t+i*.2,.1,.25);tn(r.d[0],t+.6,2,.25);e=t+2.6}"
    "else if(k=='c'){for(i=0;i<3;i++)tn([350,440],t+i*.2,.1,.2);e=t+.6}"
    "else if(k=='a'){tn([1000],t,.6,.15);e=t+.6}"
    "else if(k=='w'){tn([955],t,.33,.2);tn([1405],t+.33,.33,.2);tn([1798],t+.66,.36,.2);e=t+1.02}"
    "else if(k=='h'){for(i=0;i<15;i++)tn([1400,2060,2450,2600],t+i*.2,.1,.3);e=t+3}"
    "else if(k=='p'){tn([880],t,1.2,.2,220);tn([880],t+1.45,1.2,.2,220);e=t+2.65}"
    "else{s=r[k];c=s[1];x=t;if(!c.length){tn(s[0],t,3,.25);e=t+3}"
    "else while(x-t<4)for(i=0;i<c.length;i++){if(i%2==0){tn(s[0],x,c[i]/1000,.25);e=x+c[i]/1000}x+=c[i]/1000}}"
    "cur=b;b.textContent='\\u25A0 Stop';tm=setTimeout(stop,(e-t)*1000+150)}"
    "fm.addEventListener('change',up);up();";

static __attribute__((noinline)) int append_tone_preview(char *buf, size_t cap, int off, const char *effective)
{
    static const struct { char key; const char *id_key, *name, *use; bool by_region; } ROWS[] = {
        { 'd', "tones.pv.dial",     "Dial tone",           "Handset lifted: ready for a number", true },
        { 'x', "tones.pv.dialout",  "Second dial tone",    "After 9, for a call through the paired mobile phone", true },
        { 'r', "tones.pv.ringback", "Ringback",            "The phone you called is ringing", true },
        { 'b', "tones.pv.busy",     "Busy",                "The phone you called is in use", true },
        { 'o', "tones.pv.reorder",  "Reorder (fast busy)", "The call can't go through: hang up and try again", true },
        { 'w', "tones.pv.intercept","Wrong number tone",   "Before the \"number you dialed\" message (North America only)", false },
        { 'c', "tones.pv.confirm",  "Confirmation",        "A dialed setting was accepted", false },
        { 'a', "tones.pv.beep",     "Record beep",         "Start speaking: a message is being recorded", false },
        { 'h', "tones.pv.offhook",  "Off-hook alert",      "The handset was left off the hook (much louder on the phone)", false },
        { 'p', "tones.pv.power",    "Power warning",       "First pickup after a power problem", false },
    };
    static const char *const FIXED[] = { "955, 1405, 1798 Hz, one after another", "350 + 440 Hz, three short beeps",
                                         "1000 Hz, 0.6 s", "1400 + 2060 + 2450 + 2600 Hz, 0.1 s on, 0.1 s off",
                                         "880 Hz sliding down to 220 Hz, twice" };
    off = appendf(buf, cap, off,
        "<h3>%s</h3><table class=\"mini\" id=\"tonet\"><tr><th>%s</th><th>%s</th><th>%s</th><th></th></tr>",
        i18n_str("tones.pv.title", "The tones, and a preview"),
        i18n_str("tones.pv.col_tone", "Tone"), i18n_str("tones.pv.col_use", "When you hear it"),
        i18n_str("tones.pv.col_sound", "Sound"));
    int fixed = 0;
    for (size_t i = 0; i < sizeof(ROWS) / sizeof(ROWS[0]); i++) {
        char name_key[32], use_key[32];
        snprintf(name_key, sizeof(name_key), "%s", ROWS[i].id_key);
        snprintf(use_key, sizeof(use_key), "%s.use", ROWS[i].id_key);
        off = appendf(buf, cap, off,
            "<tr id=\"tr_%c\"><td>%s</td><td>%s</td><td id=\"tn_%c\">%s</td>"
            "<td><button type=\"button\" onclick=\"play('%c',this)\">&#9654; Play</button></td></tr>",
            ROWS[i].key, i18n_str(name_key, ROWS[i].name), i18n_str(use_key, ROWS[i].use), ROWS[i].key,
            ROWS[i].by_region ? "" : FIXED[fixed], ROWS[i].key);
        if (!ROWS[i].by_region) fixed++;
    }
    off = appendf(buf, cap, off,
        "</table><p class=\"hint\">%s <span id=\"tn_g\"></span>. %s</p><script>(function(){var F='%s',T={",
        i18n_str("tones.pv.bell", "The bell rings:"),
        i18n_str("tones.pv.hint", "The preview plays through this computer or phone, not the telephone, and "
                                  "follows the region picked above before you save it."),
        effective);
    for (size_t i = 0; i < TONE_REGIONS_N; i++) {
        const tone_region_t *r = &TONE_REGIONS[i];
        const tone_region_extra_t *x = &TONE_REGION_EXTRA_FALLBACK;
        for (size_t k = 0; k < TONE_REGION_EXTRAS_N; k++)
            if (strcmp(TONE_REGION_EXTRAS[k].code, r->code) == 0) x = &TONE_REGION_EXTRAS[k];
        char d[48], rb[48], b[48], o[48], g[40];
        js_spec(d, sizeof(d), &r->dial);
        js_spec(rb, sizeof(rb), &r->ringback);
        js_spec(b, sizeof(b), &r->busy);
        js_spec(o, sizeof(o), &x->reorder);
        js_cadence(g, sizeof(g), &x->ring);
        off = appendf(buf, cap, off, "%s:{d:%s,r:%s,b:%s,o:%s,g:%s,i:%d},", r->code, d, rb, b, o, g,
                      strcmp(r->code, "us") == 0);
    }
    off = appendf(buf, cap, off, "};");
    off = appendf(buf, cap, off, "%s", TONE_PREVIEW_JS);
    return appendf(buf, cap, off, "window.play=play})();</script>");
}

static int append_phone_settings_tab(char *buf, size_t cap, int off)
{
    int num_lines = board_hw_config_get().num_lines;

    /* An answering machine only ever has anything to answer if a call can
     * actually come IN: either a second line to call this one from (no
     * VOIP needed), or VOIP registered so a SIP call can ring it -- a
     * single-line, VOIP-off board has no path for an incoming call at all,
     * so these settings would be saved but never do anything. Not worth
     * hiding the card over (the config is harmless to leave in place for
     * whenever VOIP/a second line gets added), just flagged. */
    bool am_active = voip_is_enabled() || num_lines > 1;
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>", i18n_str("am.title", "Answering machine"));
    if (!am_active) {
        off = appendf(buf, cap, off,
            "<p class=\"hint warn-text\">%s</p>",
            i18n_str("am.inactive_hint",
                     "Nothing can ring in to trigger this yet: VOIP is off (Settings -> VOIP) "
                     "and this board only has one line, so there's no way for a call to reach "
                     "it. Settings below are saved either way — they'll take effect as soon as "
                     "VOIP is enabled or a second line is configured."));
    }
    off = appendf(buf, cap, off, "<div class=\"amcols\">");
    for (int l = 0; l < num_lines; l++) {
        board_am_cfg_t am = board_am_get(l);
        char greeting[STORAGE_MAX_NAME];
        telephony_am_greeting_name(greeting, sizeof(greeting), l);
        uint8_t probe;
        size_t got;
        bool have_greeting = (storage_read(greeting, &probe, sizeof(probe), &got) == ESP_OK);

        char line_h3[32], save_line[48];
        snprintf(line_h3, sizeof(line_h3), i18n_str("status.line.title", "Line %d"), l + 1);
        snprintf(save_line, sizeof(save_line), i18n_str("speaker.save_line", "Save line %d"), l + 1);
        off = appendf(buf, cap, off,
            "<div class=\"amcol\"><h3>%s</h3>"
            "<form method=\"POST\" action=\"/answering_machine\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
            "<label>%s "
            "<input type=\"number\" name=\"rings\" value=\"%u\" min=\"%d\" max=\"%d\" required></label>"
            "<label>%s "
            "<input type=\"number\" name=\"max_secs\" value=\"%u\" min=\"%u\" max=\"%u\" required></label>",
            line_h3, l,
            am.enabled ? " checked" : "", i18n_str("general.offhook.enabled", "Enabled"),
            i18n_str("am.rings_label", "Rings before answering"),
            (unsigned)am.rings, BOARD_AM_RINGS_MIN, BOARD_AM_RINGS_MAX,
            i18n_str("am.max_secs_label", "Max message length (seconds)"),
            (unsigned)(am.max_ms / 1000), (unsigned)(BOARD_AM_MAX_MS_MIN / 1000),
            (unsigned)(BOARD_AM_MAX_MS_MAX / 1000));
        if (num_lines > 1) {
            off = appendf(buf, cap, off,
                "<label><input type=\"checkbox\" name=\"no_other\" value=\"1\"%s> "
                "%s</label>",
                am.other_line ? "" : " checked",
                i18n_str("am.no_other_label", "Do not answer calls from this board's other line"));
        }
        off = appendf(buf, cap, off,
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form>",
            save_line);
        if (have_greeting) {
            /* This line's own recording wins; deleting it falls back to the
             * shared default greeting below. */
            off = appendf(buf, cap, off,
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span><audio controls preload=\"none\" src=\"/media/%s?inline=1\"></audio></span></div>"
                "<form method=\"POST\" action=\"/media_delete/%s\" class=\"settings-form\" "
                "onsubmit=\"return confirm('%s')\">"
                "<input type=\"hidden\" name=\"return_to\" value=\"/settings?tab=phone\">"
                "<div class=\"toolbar sub\"><button type=\"submit\">%s</button></div></form>",
                i18n_str("am.greeting_own", "Greeting: your recording"), greeting, greeting,
                i18n_str("am.use_default_confirm",
                         "Delete this line's recorded greeting and use the default one?"),
                i18n_str("am.use_default", "Use the default greeting instead"));
        } else {
            off = appendf(buf, cap, off,
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span><audio controls preload=\"none\" src=\"/media/%s?inline=1\"></audio></span></div>",
                i18n_str("am.greeting_default", "Greeting: default"), AM_DEFAULT_GREETING_NAME);
        }
        off = appendf(buf, cap, off, "</div>");
    }

    /* The shared default greeting's text, for text-to-speech -- same
     * mechanism as the Operator and Record prompts. Until generated, the
     * one built into the firmware plays. */
    off = appendf(buf, cap, off,
        "<div class=\"amcol\"><h3>%s</h3>", i18n_str("am.default_title", "Default greeting"));
    off = append_prompt_field_rows(buf, cap, off, AM_DEFAULT_GREETING_NAME,
                                   "Leave a message after the beep.", 3);
    off = appendf(buf, cap, off, "</div></div>"); /* column, amcols */
    off = append_hint(buf, cap, off,
        i18n_str("am.hint_lead",
                 "Each line plays its own recorded greeting if it has one, otherwise the "
                 "default greeting above. To record a line's own greeting, pick up that "
                 "line's phone and dial 8-9-9."),
        i18n_str("am.hint_detail",
                 "The default is built in (\"Leave a message after the beep\") until you "
                 "generate your own wording with text-to-speech above. To record a line's "
                 "own greeting: pick up that line's phone, dial 8-9-9, speak after the beep, "
                 "and hang up (or pause ~8s) to save — it replaces the previous one. After "
                 "the configured rings, the line auto-answers, plays the greeting then a "
                 "beep, then records the caller — capped at the length above or ~8s of "
                 "silence, whichever comes first. Picking up the handset at any point takes "
                 "the call live instead."));
    off = appendf(buf, cap, off,
        "</div>"
        "<script>%s</script>",
        RECORDING_RELOAD_JS);
    off = append_regen_card(buf, cap, off);

    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>", i18n_str("speaker.title", "Speaker (earpiece) volume"));
    for (int l = 0; l < num_lines; l++) {
        uint8_t vol = board_speaker_volume_get(l, ES8388_DEFAULT_SPK_VOL);
        /* Shown in the same steps as the bring-up `spkamp` command (1.5 dB each,
         * 30 = the codec's 0 dB point), so a number read off one works in the
         * other. The bar under the slider is green up to the highest level the
         * Diagnostics audio-level check found clean on THIS board, amber above. */
        char line_label[32];
        snprintf(line_label, sizeof(line_label), i18n_str("status.line.title", "Line %d"), l + 1);
        char save_line[48];
        snprintf(save_line, sizeof(save_line), i18n_str("speaker.save_line", "Save line %d"), l + 1);
        unsigned clean = board_speaker_clean_max_get(l);
        int shown = vol < SPK_MIN ? SPK_MIN : vol > SPK_MAX ? SPK_MAX : vol;
        char clean_note[160], bar[96] = "";
        if (clean) {
            unsigned c = clean < SPK_MIN ? SPK_MIN : clean > SPK_MAX ? SPK_MAX : clean;
            snprintf(bar, sizeof(bar), "<div class=\"levelbar\"><i style=\"width:%u%%\"></i></div>",
                     (c - SPK_MIN) * 100u / (SPK_MAX - SPK_MIN));
            snprintf(clean_note, sizeof(clean_note), i18n_str("speaker.clean_known",
                     "Clean up to level %u on this board (green); above it the tone may distort."), clean);
        } else {
            snprintf(clean_note, sizeof(clean_note), "%s", i18n_str("speaker.clean_unknown",
                     "Not measured yet: run the Line audio level check on the Diagnostics tab."));
        }
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/speaker_volume\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<label>%s <input type=\"range\" name=\"vol\" min=\"%d\" max=\"%d\" step=\"1\" "
            "value=\"%d\" oninput=\"spkLive(%d,this.value)\"> "
            "<span id=\"spkpct%d\">Level %d (%.1f dB)</span></label>%s"
            "<span class=\"fieldhint\">%s</span>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form>",
            l, line_label, SPK_MIN, SPK_MAX, shown, l, l, shown, (shown - 30) * 1.5, bar,
            clean_note, save_line);
    }
    off = appendf(buf, cap, off,
        "<p class=\"hint\">%s</p></div>",
        i18n_str("speaker.hint",
                 "Drag during a call to hear the change, then press Save. 30 is the default." HINT_FOLD
                 "Each step is 1.5 dB, and 30 is 0 dB. Set too high, the phone line's input "
                 "distorts, which sounds like a harsh dial tone." HINT_FOLD_END));
    bool tone_follow_lang = board_tone_follow_language_get();
    char cur_lang[8], cur_region[8];
    board_language_get(cur_lang, sizeof(cur_lang));
    board_tone_region_get(cur_region, sizeof(cur_region));

    /* With "follow my language" on, show the region that's actually in
     * effect rather than the stored one -- otherwise the dropdown sits on a
     * stale value and the card looks broken. Same derivation tones.c uses. */
    const char *effective = cur_region;
    if (tone_follow_lang) {
        effective = "us";
        for (size_t i = 0; i < TONE_LANG_DEFAULTS_N; i++) {
            if (strcmp(TONE_LANG_DEFAULTS[i].lang, cur_lang) == 0) {
                effective = TONE_LANG_DEFAULTS[i].region;
                break;
            }
        }
    }

    char region_opts[1024] = "";
    {
        int o = 0;
        for (size_t i = 0; i < TONE_REGIONS_N && o < (int)sizeof(region_opts) - 96; i++) {
            o += snprintf(region_opts + o, sizeof(region_opts) - o,
                          "<option value=\"%s\"%s>%s</option>",
                          TONE_REGIONS[i].code,
                          strcmp(TONE_REGIONS[i].code, effective) == 0 ? " selected" : "",
                          TONE_REGIONS[i].name);
        }
    }

    /* The language->region map, shown inline: "French" meaning France and
     * not Canada is exactly the kind of thing nobody should have to guess. */
    char lang_map[640] = "";
    {
        int o = 0;
        for (size_t i = 0; i < TONE_LANG_DEFAULTS_N && o < (int)sizeof(lang_map) - 80; i++) {
            const char *rname = TONE_LANG_DEFAULTS[i].region;
            for (size_t r = 0; r < TONE_REGIONS_N; r++)
                if (!strcmp(TONE_REGIONS[r].code, TONE_LANG_DEFAULTS[i].region))
                    rname = TONE_REGIONS[r].name;
            o += snprintf(lang_map + o, sizeof(lang_map) - o,
                          "<tr><td>%s</td><td>%s</td></tr>",
                          TONE_LANG_DEFAULTS[i].lang, rname);
        }
    }

    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"tones\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/tone_lang_set\" class=\"settings-form\" id=\"tonef\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s "
        "onchange=\"this.form.region.style.opacity=this.checked?'.45':'1';\"> %s</label>"
        "<label>%s</label>"
        "<select name=\"region\" style=\"opacity:%s\" "
        "onchange=\"this.form.enabled.checked=false;this.style.opacity='1';\">%s</select>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "<p class=\"hint\">%s</p>"
        "<details><summary>%s</summary>"
        "<table class=\"mini\"><tr><th>%s</th><th>%s</th></tr>%s</table>"
        "<p class=\"hint\">%s</p></details>"
        "</form>",
        i18n_str("tones.region.title", "Dial tone region"),
        tone_follow_lang ? " checked" : "",
        i18n_str("tones.region.follow_label", "Follow my UI language"),
        i18n_str("tones.region.select_label", "Or pick a region (greyed while following; choosing one stops following)"),
        tone_follow_lang ? ".45" : "1", region_opts,
        i18n_str("general.button.save", "Save"),
        i18n_str("tones.region.hint",
                 "Dial tone, ringback and busy differ by country &mdash; frequencies and cadence "
                 "both. This is independent of the interface language, so Canadian French gets "
                 "North American tones with a French UI. Takes effect on the next dial tone, no "
                 "reboot."),
        i18n_str("tones.region.map_summary", "What each language maps to"),
        i18n_str("tones.region.map_lang", "Language"),
        i18n_str("tones.region.map_region", "Region"),
        lang_map,
        i18n_str("tones.region.map_hint",
                 "Used only while <b>Follow my UI language</b> is ticked. Anything not listed "
                 "&mdash; English especially, which could mean the US, the UK, Australia or "
                 "India &mdash; falls back to North America, so untick the box and pick a region "
                 "if that's not what you want."));
    off = append_tone_preview(buf, cap, off, effective);
    off = appendf(buf, cap, off, "</div>");

    board_offhook_alert_t roh = board_offhook_alert_get();
    char roh_status[48];
    if (roh.enabled) {
        snprintf(roh_status, sizeof(roh_status),
                 i18n_str("general.offhook.status_on", "on, after %u s"), (unsigned)roh.seconds);
    } else {
        snprintf(roh_status, sizeof(roh_status), "%s", i18n_str("general.offhook.status_off", "off"));
    }
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<form method=\"POST\" action=\"/offhook_alert\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
        "<label>%s "
        "<input type=\"number\" name=\"seconds\" value=\"%u\" min=\"%d\" max=\"%d\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("general.offhook.title", "Off-hook alert"),
        i18n_str("general.current", "Current"), roh_status,
        roh.enabled ? " checked" : "", i18n_str("general.offhook.enabled", "Enabled"),
        i18n_str("general.offhook.seconds_label", "Seconds on dial tone before the alert"),
        (unsigned)roh.seconds, BOARD_OFFHOOK_ALERT_MIN_S, BOARD_OFFHOOK_ALERT_MAX_S,
        i18n_str("general.button.save", "Save"));
    off = append_hint(buf, cap, off,
        i18n_str("general.offhook.hint_lead",
                 "Plays the standard \"receiver off-hook\" alert if dial tone sits untouched "
                 "too long."),
        i18n_str("general.offhook.hint_detail",
                 "A handset left off the hook sits on dial tone forever, and the line is "
                 "unreachable the whole time (callers get busy) with nothing to draw attention "
                 "to it. This plays the loud, warbling \"receiver off-hook\" alert real phone "
                 "switches use (1400+2060+2450+2600&nbsp;Hz, 100&nbsp;ms on/off, per Telcordia "
                 "GR-506-CORE) once dial tone has gone untouched this long. Hanging up stops "
                 "it. The clock restarts on every return to dial tone, so only a genuinely "
                 "forgotten handset ever reaches it. Takes effect on the next dial tone — no "
                 "reboot."));
    off = appendf(buf, cap, off, "</div>");

    if (num_lines > 1) {
        board_intercom_t ic = board_intercom_get();
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>%s</h2>"
            "<form method=\"POST\" action=\"/intercom\" class=\"settings-form\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
            "<label>%s "
            "<input type=\"number\" name=\"seconds\" value=\"%u\" min=\"%d\" max=\"%d\" required></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form>",
            i18n_str("intercom.title", "Intercom"),
            ic.enabled ? " checked" : "", i18n_str("intercom.enabled", "Ring the other line when I pick up and don't dial"),
            i18n_str("intercom.seconds_label", "Seconds to wait on dial tone first"),
            (unsigned)ic.seconds, BOARD_INTERCOM_MIN_S, BOARD_INTERCOM_MAX_S,
            i18n_str("general.button.save", "Save"));
        off = append_hint(buf, cap, off,
            i18n_str("intercom.hint_lead",
                     "Pick up and wait: the other phone rings with a short double ring. Dial a "
                     "number first and it's a normal call."),
            i18n_str("intercom.hint_detail",
                     "After the wait, the other line rings two short bursts, a pause, and "
                     "repeats (a distinctive ring, so it's recognisably the other room and not an "
                     "outside call). If the other handset is already up and idle, the two "
                     "lines are connected straight away. If it's busy you hear busy. Nothing "
                     "to switch off or on in the moment: dialling any digit before the wait "
                     "ends gives the usual dial plan. Applies from the next dial tone."));
        off = appendf(buf, cap, off, "</div>");
    }

    {
        bool nw = board_nowifi_tone_get();
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>No Wi-Fi tone</h2>"
            "<form method=\"POST\" action=\"/nowifi_tone\" class=\"settings-form\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> Busy tone instead of dial tone "
            "while the board isn't on Wi-Fi</label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>"
            "<p class=\"hint\">Tells you at a glance that calls between boards and VoIP won't work. Dialling still "
            "works (dial 888 to reach Wi-Fi setup). Off by default, since a board works without Wi-Fi.</p></div>",
            nw ? " checked" : "");
    }

    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"numpause\"><h2>Pause that ends a number</h2>"
        "<form method=\"POST\" action=\"/number_pause\" class=\"settings-form\">"
        "<label>Seconds <input type=\"number\" name=\"seconds\" min=\"%d\" max=\"%d\" value=\"%u\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>"
        "<p class=\"hint\">How long the phone waits for more digits when a shorter number is already complete "
        "(12, when 1212 also exists). %d seconds by default." HINT_FOLD
        "Too short, and a slow rotary dialler pausing mid-number gets the shorter one. On a touch-tone "
        "phone, # after the number skips the wait." HINT_FOLD_END "</p></div>",
        BOARD_NUM_PAUSE_MIN_S, BOARD_NUM_PAUSE_MAX_S, (unsigned)board_number_pause_get(), BOARD_NUM_PAUSE_DEFAULT_S);

    dialplan_modes_t *m = dialplan_modes();
    off = append_mode_card_hint(buf, cap, off, i18n_str("general.readback.title", "Digit readback"),
        m->readback_digits ? "on" : "off",
        m->readback_digits ? i18n_str("general.readback.on", "On") : i18n_str("general.readback.off", "Off"),
        i18n_str("general.button.turn_off", "Turn off"), "821",
        i18n_str("general.button.turn_on", "Turn on"), "822", -1,
        i18n_str("general.readback.hint",
                 "Speaks each digit back as you dial it: for children, or for dialling "
                 "without looking."));

    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>", i18n_str("aec.title", "Echo cancellation"));
    for (int l = 0; l < num_lines; l++) {
        uint32_t ms = board_aec_delay_get(l, AEC_DEFAULT_DELAY_MS);
        bool aec_on = aec_is_enabled(l);
        char line_label[32], delay_label[32];
        snprintf(line_label, sizeof(line_label), i18n_str("status.line.title", "Line %d"), l + 1);
        snprintf(delay_label, sizeof(delay_label), i18n_str("aec.line_delay", "Line %d delay"), l + 1);
        char measure_line[48];
        snprintf(measure_line, sizeof(measure_line), i18n_str("aec.measure_line", "Measure line %d"), l + 1);
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span class=\"pill %s\">%s</span></div>"
            "<div class=\"toolbar sub\">"
            "<form method=\"POST\" action=\"/aec_enable\" style=\"display:inline\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<input type=\"hidden\" name=\"on\" value=\"1\">"
            "<button type=\"submit\">%s</button></form> "
            "<form method=\"POST\" action=\"/aec_enable\" style=\"display:inline\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<input type=\"hidden\" name=\"on\" value=\"0\">"
            "<button type=\"submit\">%s</button></form>"
            "</div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span>%u ms</span></div>"
            "<div class=\"toolbar sub\">"
            "<button type=\"button\" id=\"aecbtn%d\" onclick=\"aecMeasure(%d)\">%s</button>"
            "</div><div id=\"aecresult%d\" class=\"hint\"></div>",
            line_label, aec_on ? "on" : "off", aec_on ? "ENABLED" : "off",
            l, i18n_str("aec.enable", "Enable"),
            l, i18n_str("aec.disable", "Disable"),
            delay_label, (unsigned)ms, l, l, measure_line, l);
    }
    off = appendf(buf, cap, off,
        "<p class=\"hint\"><b>%s</b></p>",
        i18n_str("aec.measure_first",
                 "Before you click Measure: pick up the handset (off-hook) and make sure the line "
                 "is not in a call. With the phone hung up the test can't hear the earpiece."));
    off = append_hint(buf, cap, off,
        i18n_str("aec.hint_lead",
                 "Measure the echo below before you press Enable. Enable is kept after "
                 "a restart."),
        i18n_str("aec.hint_detail",
                 "An uncalibrated or wrongly-delayed canceller can make echo worse, not "
                 "better. To calibrate: pick up the handset (off-hook), make sure it's not "
                 "in a call, then click Measure — it plays a short burst out the earpiece "
                 "and listens on the same line's own mic to find its local echo delay, the "
                 "number the canceller needs to align against. Each of the 3 measurements "
                 "first listens to the background for 1.5 s and only counts if it stayed "
                 "steady, so keep the room quiet and the handset still: about 7 seconds in "
                 "all. Applying saves it and "
                 "takes effect immediately, no reboot."));
    off = appendf(buf, cap, off,
        "</div>"
        "<script>"
        "var AEC_I18N={measuring:'%s',noEcho:'%s',tries:'%s',delayFmt:'%s',consistent:'%s',"
        "apply:'%s',failed:'%s',onhook:'%s',incall:'%s',noisy:'%s',failedrun:'%s',lossFmt:'%s'};"
        "function spkLive(line,vol){"
        "document.getElementById('spkpct'+line).textContent="
        "'Level '+vol+' ('+((vol-30)*1.5).toFixed(1)+' dB)';"
        "fetch('/speaker_volume_live',{method:'POST',"
        "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
        "body:'line='+line+'&vol='+vol});}"
        "function aecMeasure(line){"
        "var btn=document.getElementById('aecbtn'+line);"
        "var out=document.getElementById('aecresult'+line);"
        "btn.disabled=true;out.textContent=AEC_I18N.measuring;"
        "fetch('/aec_measure',{method:'POST',"
        "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
        "body:'line='+line})"
        ".then(function(r){return r.json();})"
        ".then(function(d){btn.disabled=false;"
        "if(d.reason){out.textContent=d.reason=='onhook'?AEC_I18N.onhook:d.reason=='noisy'?AEC_I18N.noisy:d.reason=='failed'?AEC_I18N.failedrun:AEC_I18N.incall;return;}"
        "if(!d.ok){out.textContent=AEC_I18N.noEcho+' '+d.hits+'/'+d.attempts+"
        "' '+AEC_I18N.tries;return;}"
        "var ms=d.anchor_ms;"
        "out.innerHTML=AEC_I18N.delayFmt.replace('%%1',d.delay_ms.toFixed(1))"
        ".replace('%%2',d.tail_ms.toFixed(1)).replace('%%3',d.span_ms.toFixed(0))"
        ".replace('%%4',Math.round(d.taps))+' '+d.hits+'/'+d.attempts+' '+AEC_I18N.consistent+' '+"
        "AEC_I18N.lossFmt.replace('%%1',d.loss_db.toFixed(0)).replace('%%2',ms)+' '+"
        "'<form method=\"POST\" action=\"/aec_delay_apply\" style=\"display:inline\">'+"
        "'<input type=\"hidden\" name=\"line\" value=\"'+line+'\">'+"
        "'<input type=\"hidden\" name=\"ms\" value=\"'+ms+'\">'+"
        "'<button type=\"submit\">'+AEC_I18N.apply.replace('%%1',ms)+'</button></form>';})"
        ".catch(function(){btn.disabled=false;out.textContent=AEC_I18N.failed;});"
        "}"
        "</script>",
        i18n_str("aec.js.measuring", "Measuring..."),
        i18n_str("aec.js.no_echo", "No echo detected in"),
        i18n_str("aec.js.tries", "tries — off-hook and not in a call?"),
        i18n_str("aec.js.delay_fmt", "Delay %1ms, tail %2ms, span ~%3ms (%4 taps),"),
        i18n_str("aec.js.consistent", "consistent."),
        i18n_str("aec.js.apply", "Use %1 ms"),
        i18n_str("aec.js.failed", "Measurement failed."),
        i18n_str("aec.js.onhook", "Pick up the handset first (the test needs it off-hook), then click Measure again."),
        i18n_str("aec.js.incall", "This line is in a call or ringing. Finish or hang up, then pick up and measure again."),
        i18n_str("aec.js.noisy", "The background noise kept changing during the 1.5 s it listens first. Quiet the room, hold the handset still, and measure again."),
        i18n_str("aec.js.failedrun", "The test could not run: no audio came back from this line, or the board is short of memory. Check the Diagnostics log, or run echoprobe from the console."),
        i18n_str("aec.js.loss", "The echo comes back %1 dB quieter than the earpiece signal. The canceller should start a little before the echo does: %2 ms."));

    bool fx_on = board_voice_fx_enabled_get();
    telephony_fx_key_t keys[TEL_FX_KEYED];
    telephony_fx_keys(keys);
    char k_norm = telephony_fx_key(VOICE_FX_NONE), k_chip = telephony_fx_key(VOICE_FX_CHIPMUNK),
         k_rob = telephony_fx_key(VOICE_FX_ROBOT), k_dal = telephony_fx_key(VOICE_FX_DALEK),
         k_trem = telephony_fx_key(VOICE_FX_TREMOLO);
    char lead[240];
    snprintf(lead, sizeof(lead), i18n_str("voicefx.hint_keys",
             "During a call, press or dial %c for a chipmunk voice, %c robot, %c Dalek or "
             "%c tremolo, and %c to go back to normal. Both phones hear it."),
             k_chip, k_rob, k_dal, k_trem, k_norm);
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/voice_fx_enabled\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"form\" value=\"1\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("voicefx.title", "Voice effects (experimental)"),
        fx_on ? " checked" : "",
        i18n_str("voicefx.enabled", "Enable audio effects during calls (experimental, off by default)"),
        i18n_str("general.button.save", "Save"));
    off = append_hint(buf, cap, off, lead,
        i18n_str("voicefx.hint_detail",
                 "Works on any call: between this board's two phones, or over Wi-Fi to another "
                 "board or a phone line. The board where the key is pressed changes both voices, "
                 "so the far end needs nothing special. The key's tone also reaches the other "
                 "phone as a short beep. On a VoIP call to an automated phone menu, turn this off "
                 "so menu choices don't change your voice. Also applies to dialling 322 "
                 "(chipmunk) and 324 (Dalek). Each effect's key can be changed: <b>change</b> "
                 "next to it, or on the Dial codes tab."));
    /* One column per effect: its key, then a slider per VOICE_FX_PARAMS entry. */
    static const struct { voice_fx_t fx; const char *i18n, *title; } FX_GROUPS[] = {
        { VOICE_FX_CHIPMUNK, "voicefx.g.chip",  "Chipmunk" },
        { VOICE_FX_ROBOT,    "voicefx.g.robot", "Robot" },
        { VOICE_FX_DALEK,    "voicefx.g.dalek", "Dalek" },
        { VOICE_FX_TREMOLO,  "voicefx.g.trem",  "Tremolo" },
    };
    const char *change = i18n_str("voicefx.change_key", "change");
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/voice_fx_tune\" class=\"settings-form\"><div class=\"fxcols\">");
    for (size_t g = 0; g < sizeof(FX_GROUPS) / sizeof(FX_GROUPS[0]); g++) {
        const char *title = i18n_str(FX_GROUPS[g].i18n, FX_GROUPS[g].title);
        off = appendf(buf, cap, off,
            "<div><h3>%s <span class=\"fxkey\">%s <b>%c</b> "
            "<button type=\"button\" onclick=\"fxKey(%d,'%s','%c')\">%s</button></span></h3>",
            title, i18n_str("voicefx.key", "key"), telephony_fx_key(FX_GROUPS[g].fx),
            (int)FX_GROUPS[g].fx, title, telephony_fx_key(FX_GROUPS[g].fx), change);
        for (int i = 0; i < VFX_NPARAMS; i++) {
            const voice_fx_param_info_t *p = &VOICE_FX_PARAMS[i];
            if (p->fx != FX_GROUPS[g].fx) continue;
            char key[32];
            snprintf(key, sizeof(key), "voicefx.p.%s", p->key);
            int v = voice_fx_param((voice_fx_param_t)i);
            off = appendf(buf, cap, off,
                "<label>%s <input type=\"range\" name=\"p%d\" min=\"%d\" max=\"%d\" step=\"%d\" "
                "value=\"%d\" oninput=\"fxTune(this,%d,'%s')\"> <span>%d%s</span></label>",
                i18n_str(key, p->label), i, p->min, p->max, p->step, v, i, p->unit, v, p->unit);
        }
        off = appendf(buf, cap, off, "</div>");
    }
    off = appendf(buf, cap, off,
        "</div><p class=\"fxkey\">%s: %s <b>%c</b> "
        "<button type=\"button\" onclick=\"fxKey(0,'%s','%c')\">%s</button></p>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button>"
        "<button type=\"submit\" name=\"defaults\" value=\"1\">%s</button></div>"
        "</form>"
        "<script>function fxTune(el,i,u){el.nextElementSibling.textContent=el.value+u;"
        "fetch('/voice_fx_tune',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
        "body:'live=1&p'+i+'='+el.value});}"
        "function fxKey(fx,name,cur){var k=prompt('%s'.replace('%%1',name),cur);if(k===null)return;"
        "fetch('/fx_key_set',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
        "body:'fx='+fx+'&key='+encodeURIComponent(k.trim())}).then(function(r){return r.text().then("
        "function(t){if(r.ok)location.reload();else alert(t);});});}</script>"
        "<p class=\"hint\">%s</p></div>",
        i18n_str("voicefx.normal_key", "Back to your own voice"), i18n_str("voicefx.key", "key"),
        k_norm, i18n_str("voicefx.normal", "Normal voice"), k_norm, change,
        i18n_str("general.button.save", "Save"),
        i18n_str("voicefx.defaults", "Defaults"),
        i18n_str("voicefx.key_prompt", "Key for %1 during a call: 0-9, * or #. Leave it empty for the original key."),
        i18n_str("voicefx.tune_hint",
                 "Drag during a call to hear it change (not saved yet), then click Save. "
                 "Defaults puts the sliders back, not the keys. On a VoIP call, the settings of "
                 "the board where the key was pressed are the ones heard."));


    return off;
}

/* append_file_select() (a <select> of every already-uploaded playable file,
 * for "point this code at an existing file") was removed along with the two
 * forms that used it -- per-row "use existing file" and "add a code for an
 * existing file", both on the Dial Codes tab. Reasoning: the only realistic
 * use for reassigning a code's audio is replacing what it plays, and
 * delete-then-add-with-new-upload already covers that in one obvious step,
 * without a second, rarely-used path to keep in sync (and without the
 * per-row storage_list_internal()+storage_list_bundled() rescan each
 * dropdown used to cost -- see SETTINGS_TABS's comment on why page weight
 * matters here). Recoding an existing entry's number (dialcode_set_code_handler,
 * still below) is unaffected -- that was never file-picker-based. */

/* Dial Codes tab: one mutable code<->filename table covers both the builtin
 * "silly audio" clips and anything a user adds -- see dialplan_clip_entry_t.
 * Each row's code and audio file are independently editable; builtin rows
 * can't be deleted, only recoded/re-pointed at a different file. Operator
 * help (dial 0) isn't here -- its code is fixed and its audio is replaced
 * from Settings -> Operator instead. */
/* Renders a "prompt text" form (POST /prompt_text_set) for the WAV named
 * `clip_name` -- used on the Operator, Record, and (per-row) Dial Codes
 * pages so each spoken clip's desired text lives right next to the setting
 * it belongs to, rather than on a separate "Prompts" page. Saving text here
 * doesn't generate audio: firmware/bringup/gen_prompt.py --sync reads it
 * back off the board (gated by the shared setup password, see
 * voip_setup_password()'s doc comment in voip.h), synthesizes it locally,
 * and uploads the WAV -- which is what actually clears "pending". */
/* `default_text` (NULL for none) is shown pre-filled when nothing's been
 * tracked for `clip_name` yet -- a starting point to edit, not itself
 * persisted anywhere until the user actually saves it. Used for the
 * Operator prompt specifically (a sensible greeting to edit rather than a
 * blank box); other callers pass NULL. */
static int append_prov_result(char *buf, size_t cap, int off, const char *id, bool ok, const char *msg);

/* The last "Generate on server" result, shown under that one prompt. */
static char s_tts_name[PROMPT_NAME_MAX];
static char s_tts_msg[VOIP_PROV_MSG_LEN];
static bool s_tts_ok;

static int append_prompt_field(char *buf, size_t cap, int off, const char *clip_name,
                                const char *default_text)
{
    return append_prompt_field_rows(buf, cap, off, clip_name, default_text, 4);
}

static int append_prompt_field_rows(char *buf, size_t cap, int off, const char *clip_name,
                                     const char *default_text, int rows)
{
    prompt_entry_t pe;
    bool have = prompts_get(clip_name, &pe);
    const char *text = have ? pe.text : (default_text ? default_text : "");
    /* Generated once but the file is gone (internal flash wiped by a new
     * partition layout, or deleted): pending again, so --sync remakes it. */
    bool missing = have && pe.generated && !storage_has_own(clip_name);
    bool pending = have && (prompts_text_pending(&pe) || missing);

    char etext[PROMPT_TEXT_MAX * 6];
    html_escape(text, etext, sizeof(etext));
    char ename[PROMPT_NAME_MAX * 6];
    html_escape(clip_name, ename, sizeof(ename));

    const char *status = have
        ? (missing ? "Pending: the generated audio file is missing."
           : pending ? "Pending: text changed since last generate."
                     : "Up to date with the generated audio.")
        : (text[0] ? ""   /* the built-in text, shown as it is: nothing to flag */
                   : "No text set — this clip stays silent/skipped until generated.");
    if (weather_pack_speaks(clip_name))
        status = "The voice pack's own message plays now, in its language. To use your own words, write them here in "
                 "that language and generate the audio.";

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/prompt_text_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"name\" value=\"%s\">"
        "<label>Spoken prompt text"
        "<textarea name=\"text\" maxlength=\"%d\" rows=\"%d\"%s placeholder="
        "\"Leave blank for no spoken prompt\">%s</textarea>"
        "<span class=\"fieldhint\">%s Type <code>{{boardname}}</code> to say this "
        "board's name.</span>"
        "</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">Save text</button>%s</div>",
        ename, PROMPT_TEXT_MAX - 1, rows, have ? "" : " data-trv", etext, status,
        /* Offered once a provisioner is set up, unless it has said it has no TTS. */
        (voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled()) && voip_prov_tts_state() != 0)
            ? "<button type=\"submit\" class=\"primary\" formaction=\"/prompt_tts\" "
              "title=\"Save the text, have your VoIP server speak it, and store the audio here\">"
              "Save &amp; generate on server</button>" : "");
    if (s_tts_msg[0] && strcmp(s_tts_name, clip_name) == 0) {
        char rid[PROMPT_NAME_MAX + 8];
        snprintf(rid, sizeof(rid), "tts-%s", clip_name);
        off = append_prov_result(buf, cap, off, rid, s_tts_ok, s_tts_msg);
    }
    off = appendf(buf, cap, off, "</form>");

    /* A ready-to-paste --sync command for just this one clip (--only), with
     * the real secret filled in -- at the user's request, plaintext rather
     * than the usual masked-bullets treatment (compare the Setup password
     * card on the General tab). That's a deliberate exception, not
     * an oversight: this secret already has no confidentiality left to
     * protect once you can load this settings page at all, since that same
     * card lets that same visitor read/replace it (masked only against
     * shoulder-surfing the input box, not against page access) and reuse it
     * to hit /api/prompt_requests directly. Spelling it out here just saves
     * a trip up the page and a manual copy. */
    const char *pw = voip_setup_password();
    if (pw[0] && !s_viewer_signed_in) {
        off = appendf(buf, cap, off,
            "<p class=\"hint\"><a href=\"/login?then=/settings\">Sign in</a> to see this clip's "
            "ready-to-paste <code>gen_prompt.py --sync</code> command.</p>");
    } else if (pw[0]) {
        char ip[16];
        wifi_get_ip_str(ip, sizeof(ip));
        char cmd[256];
        snprintf(cmd, sizeof(cmd),
                 "firmware/bringup/gen_prompt.py --sync %s --secret \"%s\" --only %s",
                 ip, pw, clip_name);
        char ecmd[256 * 6];
        html_escape(cmd, ecmd, sizeof(ecmd));
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Generate + upload this clip's audio (run from the repo root):"
            "<br><code style=\"user-select:all\">%s</code></p>", ecmd);
    } else {
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Generate + upload with "
            "<code>firmware/bringup/gen_prompt.py --sync HOST --secret ...</code> "
            "(local text-to-speech, no server dependency) — set a setup password "
            "under Settings &rarr; General to get an exact, ready-to-paste command here.</p>");
    }
    return off;
}

/* General tab. Gates the prompt-generation tooling (append_prompt_field()'s
 * ready-to-paste gen_prompt.py command, GET /api/prompt_requests off-LAN).
 * Shown pre-filled: the same value is printed in plain text in every
 * prompt field's command anyway. */
static int append_setup_password_card(char *buf, size_t cap, int off)
{
    char epw[80 * 6];
    html_escape(s_viewer_signed_in ? voip_setup_password() : "", epw, sizeof(epw));
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Setup password</h2>");
    off = append_hint(buf, cap, off,
        "Used by the generate-audio commands on the Dial Codes and Phone tabs. Each board "
        "gets its own random one; change it only if you want to.",
        "Not needed to make or receive calls. It lets "
        "<code>firmware/bringup/gen_prompt.py --sync HOST --secret ...</code> fetch this "
        "board's prompt text and push back the generated audio — every prompt-text field "
        "shows a ready-to-paste copy of that command with this password filled in. It is "
        "also the credential for <code>GET /api/prompt_requests?secret=...</code>, enforced "
        "only for callers off this board's own LAN (e.g. over a VPN); anyone on the LAN can "
        "already read this page.");
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/voip_setup_password\" class=\"settings-form\">"
        "<label>Password"
        "<div class=\"pw-field\">"
        "<input type=\"password\" id=\"setup_pw_input\" name=\"password\" value=\"%s\" "
        "autocomplete=\"off\">"
        "<button type=\"button\" class=\"pw-toggle\" aria-label=\"Show password\" "
        "onclick=\"var i=document.getElementById('setup_pw_input');var show=i.type==='password';"
        "i.type=show?'text':'password';this.classList.toggle('is-visible',show);"
        "this.setAttribute('aria-label',show?'Hide password':'Show password');\">"
        "<svg class=\"icon-eye\" viewBox=\"0 0 24 24\" width=\"18\" height=\"18\" fill=\"none\" "
        "stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\">"
        "<path d=\"M1 12s4-7 11-7 11 7 11 7-4 7-11 7-11-7-11-7z\"/><circle cx=\"12\" cy=\"12\" r=\"3\"/></svg>"
        "<svg class=\"icon-eye-off\" viewBox=\"0 0 24 24\" width=\"18\" height=\"18\" fill=\"none\" "
        "stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\">"
        "<path d=\"M17.94 17.94A10.94 10.94 0 0 1 12 19c-7 0-11-7-11-7a18.5 18.5 0 0 1 5.06-5.94M9.9 4.24A9.12 "
        "9.12 0 0 1 12 4c7 0 11 7 11 7a18.5 18.5 0 0 1-2.16 3.19m-6.72-1.07a3 3 0 1 1-4.24-4.24\"/>"
        "<line x1=\"1\" y1=\"1\" x2=\"23\" y2=\"23\"/></svg>"
        "</button>"
        "</div>"
        "</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">Save</button></div>"
        "</form></div>",
        epw);
    return off;
}

/* General tab: the optional web password (webauth.h). Pages stay readable
 * without it; changes need a sign-in. */
#define WEB_RESET_HINT \
        "Forgot it? Hold the board's <b>BOOT</b> button 3 seconds and let go: in the rescue "\
        "Wi-Fi network that starts, this page works without the password and can remove it. "\
        "Holding BOOT 10 seconds removes it too, along with the saved Wi-Fi networks."

static int append_web_password_card(char *buf, size_t cap, int off)
{
    static const struct { int days; const char *label; } DURATIONS[] = {
        { 0, "Until I close the browser" }, { 1, "1 day" }, { 7, "7 days" },
        { 30, "30 days" }, { 90, "90 days" }, { 365, "1 year" },
    };
    int cur_days = webauth_session_days();
    /* Escaped hint: sized to the hint and freed below, not a fixed buffer. */
    char hint[WEBAUTH_HINT_BYTES + 1];
    webauth_hint_get(hint, sizeof(hint));
    size_t esc_cap = strlen(hint) * 6 + 1;
    char *hint_esc = malloc(esc_cap);
    if (hint_esc) html_escape(hint, hint_esc, esc_cap);

    char opts[600] = "";
    int oo = 0;
    for (size_t k = 0; k < sizeof(DURATIONS) / sizeof(DURATIONS[0]); k++) {
        oo = appendf(opts, sizeof(opts), oo, "<option value=\"%d\"%s>%s</option>", DURATIONS[k].days,
                     DURATIONS[k].days == cur_days ? " selected" : "", DURATIONS[k].label);
    }

    off = appendf(buf, cap, off, "<div class=\"card\" id=\"security\"><h2>Web password</h2>");
    if (!webauth_enabled()) {
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Off: anyone on your network can change this board's settings. "
            "With a password, settings pages can still be viewed, but changing anything, and "
            "seeing, playing, downloading or deleting recordings and stored audio, needs a "
            "sign-in (scripts pass it with <code>curl -u admin:PASSWORD</code>).</p>");
    } else if (!s_viewer_signed_in) {
        bool show = hint[0] && hint_esc;
        off = appendf(buf, cap, off,
            "<p class=\"hint\">On. <a href=\"/login?then=/settings\">Sign in</a> to change "
            "settings or the password.</p>%s%s%s<p class=\"hint\">%s</p></div>",
            show ? "<p class=\"hint\">Hint: " : "", show ? hint_esc : "", show ? "</p>" : "",
            WEB_RESET_HINT);
        free(hint_esc);
        return off;
    } else {
        const char *how = cur_days == 0 ? "until you close the browser"
                          : cur_days == 1 ? "for 1 day" : NULL;
        char how_buf[40];
        if (!how) { snprintf(how_buf, sizeof(how_buf), "for %d days", cur_days); how = how_buf; }
        off = appendf(buf, cap, off,
            "<p class=\"hint\">On, and this browser is signed in %s (or until the board "
            "restarts). The password itself never expires.</p>"
            "<div class=\"toolbar sub\">"
            "<form method=\"POST\" action=\"/logout\" style=\"display:inline\">"
            "<button type=\"submit\">Sign out</button></form> "
            "<form method=\"POST\" action=\"/web_password\" style=\"display:inline\" "
            "onsubmit=\"return confirm('Remove the web password? Anyone on your network will be "
            "able to change settings again.')\">"
            "<input type=\"hidden\" name=\"action\" value=\"remove\">"
            "<button type=\"submit\" class=\"danger\">Remove password</button></form>"
            "</div>"
            "<form method=\"POST\" action=\"/web_password\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"action\" value=\"duration\">"
            "<label>Stay signed in <select name=\"days\">%s</select></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\">Save</button></div>"
            "</form>"
            "<form method=\"POST\" action=\"/web_password\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"action\" value=\"hint\">"
            "<label>Password hint <input name=\"hint\" value=\"%s\" maxlength=\"%d\" "
            "placeholder=\"e.g. the dog's name + the year\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\">Save hint</button></div>"
            "</form>"
            "<p class=\"hint\">The hint is shown on the sign-in page to anyone who can reach this "
            "board, so describe the password; don't write it.</p>",
            how, opts, hint_esc ? hint_esc : "", WEBAUTH_HINT_MAX);
    }
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/web_password\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"action\" value=\"set\">"
        "<label>%s <input type=\"password\" name=\"password\" maxlength=\"%d\" "
        "autocomplete=\"new-password\" required></label>"
        "<label>Again <input type=\"password\" name=\"confirm\" maxlength=\"%d\" "
        "autocomplete=\"new-password\" required></label>",
        webauth_enabled() ? "New password" : "Password",
        WEBAUTH_PASSWORD_MAX, WEBAUTH_PASSWORD_MAX);
    if (!webauth_enabled()) {
        off = appendf(buf, cap, off,
            "<label>Hint (optional) <input name=\"hint\" maxlength=\"%d\" "
            "placeholder=\"shown on the sign-in page\"></label>"
            "<label>Stay signed in <select name=\"days\">%s</select></label>",
            WEBAUTH_HINT_MAX, opts);
    }
    off = appendf(buf, cap, off,
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form><p class=\"hint\">%s</p></div>",
        webauth_enabled() ? "Change password" : "Turn on", WEB_RESET_HINT);
    free(hint_esc);
    return off;
}


/* Settings -> Dial Codes -> Pin outputs. A dial code that drives one of the
 * one-line board's four spare GPIOs (18-21, wired out to header J5) high for a
 * few seconds, or toggles it: switch a relay, a MOSFET, a buzzer. */
/* Pin outputs and Home Assistant codes share one table (dialplan.h): a Home
 * Assistant code is a pin code with no pin. Lists only entries of one kind. */
static size_t list_code_entries(dialplan_pin_entry_t *out, bool ha, size_t *total)
{
    dialplan_pin_entry_t all[DIALPLAN_MAX_PIN_ACTIONS];
    size_t n = dialplan_list_pin_entries(all, DIALPLAN_MAX_PIN_ACTIONS), k = 0;
    for (size_t i = 0; i < n; i++)
        if ((all[i].gpio == DIALPLAN_PIN_NONE) == ha) out[k++] = all[i];
    if (total) *total = n;
    return k;
}

/* The spare pins as four on/off switches, set by hand: for testing a relay
 * or whatever else is wired to them. /api/auxpins keeps them current (a dial
 * code can change a pin too). */
static int append_spare_outputs_card(char *buf, size_t cap, int off, bool wide)
{
    char why[160] = "";
    bool usable = auxpins_usable(why, sizeof(why));
    int gp[AUXPINS_COUNT];
    size_t ng = auxpins_list(gp, AUXPINS_COUNT);
    off = appendf(buf, cap, off,
        "<div class=\"card%s\" id=\"outputs\"><h2>%s outputs</h2>" LIVE_BOX("aux", "Update automatically")
        "<p class=\"hint\">Switch each spare pin on (3.3 V) or off (0 V) by hand, to test a relay or "
        "whatever else is wired to it. A pin stays as you set it until you switch it again or a "
        "dial code below changes it. A restart sets them all off.</p>", wide ? " wide" : "", auxpins_header());
    if (!usable) {
        char why_esc[400];
        html_escape(why, why_esc, sizeof(why_esc));
        off = appendf(buf, cap, off, "<p class=\"hint warn-text\">Not available: %s.</p>", why_esc);
    }
    off = appendf(buf, cap, off, "<div class=\"auxsw\" id=\"auxsw\">");
    for (size_t i = 0; i < ng; i++) {
        char pl[16];
        bool on = auxpins_level(gp[i]);
        off = appendf(buf, cap, off,
            "<button type=\"button\" data-id=\"%d\" aria-pressed=\"%s\" class=\"%s\"%s>%s<b>%s</b></button>",
            gp[i], on ? "true" : "false", on ? "on" : "", usable ? "" : " disabled",
            auxpins_label(gp[i], pl, sizeof(pl)), on ? "ON" : "off");
    }
    return appendf(buf, cap, off,
        "</div><p class=\"hint\" id=\"auxmsg\"></p></div>"
        "<script>(function(){var box=document.getElementById('auxsw'),msg=document.getElementById('auxmsg');"
        "function show(j){if(!j||!j.pins)return;j.pins.forEach(function(p){"
        "var b=box.querySelector('button[data-id=\"'+p.id+'\"]');if(!b)return;"
        "b.className=p.on?'on':'';b.setAttribute('aria-pressed',p.on?'true':'false');"
        "b.querySelector('b').textContent=p.on?'ON':'off';b.disabled=!j.usable;});"
        "msg.textContent=j.usable?'':'Not available: '+j.why+'.';}"
        "box.addEventListener('click',function(e){var b=e.target.closest('button');if(!b||b.disabled)return;"
        "var on=b.getAttribute('aria-pressed')!=='true';b.disabled=true;"
        "fetch('/auxpin_set',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
        "body:'id='+b.dataset.id+'&level='+(on?1:0)}).then(function(r){return r.json();}).then(show)"
        ".catch(function(){msg.textContent='The board did not answer.';b.disabled=false;});});"
        "var auxOn=arLiveBox('aux',function(){});var ab=0;setInterval(function(){if(ab||document.hidden||!auxOn())return;ab=1;fetch('/api/auxpins').then(function(r){return r.json();})"
        ".then(show).catch(function(){}).then(function(){ab=0;});},2000);})();</script>");
}

static esp_err_t auxpins_json_handler(httpd_req_t *req)
{
    char why[160] = "";
    bool usable = auxpins_usable(why, sizeof(why));
    int gp[AUXPINS_COUNT];
    size_t ng = auxpins_list(gp, AUXPINS_COUNT);
    cJSON *root = cJSON_CreateObject();
    if (!root) { httpd_resp_send_500(req); return ESP_FAIL; }
    cJSON_AddBoolToObject(root, "usable", usable);
    cJSON_AddStringToObject(root, "why", why);
    cJSON *arr = cJSON_AddArrayToObject(root, "pins");
    for (size_t i = 0; i < ng; i++) {
        char pl[16];
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "id", gp[i]);
        cJSON_AddStringToObject(p, "label", auxpins_label(gp[i], pl, sizeof(pl)));
        cJSON_AddBoolToObject(p, "on", auxpins_level(gp[i]));
        cJSON_AddItemToArray(arr, p);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, out);
    free(out);
    return r;
}

static esp_err_t auxpin_set_handler(httpd_req_t *req)
{
    char body[64], id[8] = {0}, lv[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "id", id, sizeof(id));
    form_field(body, "level", lv, sizeof(lv));
    int gpio = atoi(id);
    bool on = lv[0] == '1';
    esp_err_t err = auxpins_set(gpio, on);
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a spare pin"); return ESP_OK;
    }
    if (err == ESP_OK) {
        char pl[16];
        activity_log("%s switched %s by hand", auxpins_label(gpio, pl, sizeof(pl)), on ? "on" : "off");
    }
    return auxpins_json_handler(req);
}

static int append_pin_actions_card(char *buf, size_t cap, int off)
{
    char why[160] = "";
    bool usable = auxpins_usable(why, sizeof(why));
    dialplan_pin_entry_t pins[DIALPLAN_MAX_PIN_ACTIONS];
    size_t used = 0;
    size_t np = list_code_entries(pins, false, &used);
    int gp[AUXPINS_COUNT];
    size_t ng = auxpins_list(gp, AUXPINS_COUNT);

    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"pins\"><h2>Pin outputs</h2>"
#if BOARD_LINE1_ON_EXPANDER
#ifdef BOARD_EXP_BIT_LINE0_PD
        "<p class=\"hint\">This board has three spare pins, <b>P5&ndash;P7</b> on header "
        "J10 (pins 3&ndash;5; pin 6 is 3.3 V, pin 7 ground). Dial"
#else
        "<p class=\"hint\">This board has four spare pins, <b>P4&ndash;P7</b> on header "
        "J10 (pins 2&ndash;5; pin 6 is 3.3 V, pin 7 ground). Dial"
#endif
        " a code and one of them goes high for a few seconds (or toggles): switch a relay or a MOSFET, sound a "
        "buzzer, flash a light. The output is <b>3.3 V</b> and only a few mA, so drive a "
        "solenoid or a lock through a relay or a MOSFET, not straight from the pin.</p>"
#else
        "<p class=\"hint\">A one-line board with no microSD card has four spare pins, "
        "<b>GPIO18&ndash;21</b>, wired to header J5. Dial a code and one of them goes "
        "high for a few seconds (or toggles): switch a relay or a MOSFET, sound a "
        "buzzer, flash a light. The output is <b>3.3 V</b> and only a few mA, so drive a "
        "solenoid or a lock through a relay or a MOSFET, not straight from the pin.</p>"
#endif
        "<p class=\"hint\">3.3 V will often switch a 5 V relay <i>module</i> (one with its own "
        "transistor or optocoupler), but check yours: a bare relay coil needs a transistor, and "
        "some modules switch on a <i>low</i> input, so a \"high\" pin would turn those off. "
#if BOARD_LINE1_ON_EXPANDER
        "The pins are low from power-up, but float for a moment while the board starts, so "
        "if the input must stay off, add a 10 k&Omega; resistor from it to ground.</p>");
#else
        "The pins float until the first code fires after a restart, so if the input must stay "
        "off, add a 10 k&Omega; resistor from it to ground.</p>");
#endif
    if (!usable) {
        char why_esc[400];
        html_escape(why, why_esc, sizeof(why_esc));
        off = appendf(buf, cap, off,
            "<p class=\"hint warn-text\">Not active: %s. The codes below are saved and "
            "start working when this changes.</p>", why_esc);
    } else {
#if BOARD_LINE1_ON_EXPANDER
        off = appendf(buf, cap, off, "<p class=\"hint\">Active.</p>");
#else
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Active. Take the four shunts off J5 first: with a shunt in, "
            "the pin is wired to the second phone line's chip.</p>");
#endif
    }

    if (np) {
        off = appendf(buf, cap, off,
            "<table class=\"table\"><tr><th>Code</th><th>Pin</th><th>Does</th>"
            "<th>Note</th><th></th></tr>");
        for (size_t i = 0; i < np; i++) {
            char desc_esc[40 * 6], act[40], pl[16];
            html_escape(pins[i].desc, desc_esc, sizeof(desc_esc));
            auxpins_label(pins[i].gpio, pl, sizeof(pl));
            if (pins[i].secs) snprintf(act, sizeof(act), "High for %u s", pins[i].secs);
            else snprintf(act, sizeof(act), "Toggle");
            off = appendf(buf, cap, off,
                "<tr><td><b>%s</b></td><td>%s%s</td><td>%s</td><td>%s</td><td>"
                "<form method=\"POST\" action=\"/pin_action_test/%s\" style=\"display:inline\">"
                "<button type=\"submit\"%s>Test</button></form> "
                "<form method=\"POST\" action=\"/pin_action_delete/%s\" style=\"display:inline\" "
                "onsubmit=\"return confirm('Remove dial code %s?')\">"
                "<button type=\"submit\" class=\"danger\">Remove</button></form></td></tr>",
                pins[i].code, pl,
                auxpins_level(pins[i].gpio) ? " &#9679; high" : "", act, desc_esc,
                pins[i].code, usable ? "" : " disabled", pins[i].code, pins[i].code);
        }
        off = appendf(buf, cap, off, "</table>");
    }

    if (used < DIALPLAN_MAX_PIN_ACTIONS) {
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/pin_action_set\" class=\"settings-form\">"
            "<label>Dial code (2&ndash;10 digits, * or #; spaces and dashes are ignored) <input name=\"code\" inputmode=\"tel\" "
            "pattern=\"[0-9*# \\(\\)\\-]{2,16}\" maxlength=\"16\" required></label>"
            "<label>Pin <select name=\"gpio\">");
        for (size_t i = 0; i < ng; i++) {
            char pl[16];
            off = appendf(buf, cap, off, "<option value=\"%d\">%s</option>", gp[i],
                          auxpins_label(gp[i], pl, sizeof(pl)));
        }
        off = appendf(buf, cap, off,
            "</select></label>"
            "<label>Seconds high (0 = toggle each time) <input name=\"secs\" type=\"number\" "
            "min=\"0\" max=\"3600\" value=\"3\" required></label>"
            "<label>Note <input name=\"desc\" maxlength=\"39\" "
            "placeholder=\"e.g. front door\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Add or update"
            "</button></div></form>");
    } else {
        off = appendf(buf, cap, off, "<p class=\"hint\">All %d slots are in use (pin outputs and "
                      "Home Assistant codes share them).</p>", DIALPLAN_MAX_PIN_ACTIONS);
    }
    return appendf(buf, cap, off, "</div>");
}

/* Settings -> HA: last card, for anyone not running Home Assistant. */
static int append_ha_other_systems_card(char *buf, size_t cap, int off)
{
    return appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Other home automation systems</h2>"
        "<p class=\"hint\">Nothing here needs Home Assistant itself. The board speaks two "
        "plain protocols, and anything that understands them works.</p>"
        "<ul class=\"hint\">"
        "<li><b>Webhook:</b> a plain HTTP POST with a small JSON body, to any <code>http://</code> "
        "address that accepts one: Node-RED, n8n, openHAB, Domoticz, Hubitat, or a script of "
        "your own.</li>"
        "<li><b>MQTT:</b> plain MQTT on port 1883 to any broker (Mosquitto, for example). Any "
        "client that can subscribe works: Node-RED, openHAB, ioBroker, Domoticz, Homey. Topics "
        "are <code>redial/&lt;id&gt;/...</code>, listed in the project's "
        "<code>docs/home-assistant.md</code>.</li>"
        "<li><b>Auto-discovery</b> is the one Home Assistant-specific part: the board announces "
        "its entities under <code>homeassistant/...</code>. A few other systems read that same "
        "format; the rest can ignore it and use the topics directly.</li>"
        "</ul>"
        "<p class=\"hint\">Only tested against a Mosquitto broker, not against any other "
        "system. Both links are plain, unencrypted HTTP and MQTT, so a service that needs "
        "HTTPS (a cloud webhook) can't be called directly; put a local relay such as Node-RED "
        "in between.</p></div>");
}

/* Settings -> Dial Codes: codes whose only job is to tell Home Assistant
 * (the "dial" event, webhook.h / mqtt_ha.h). */
static int append_ha_codes_card(char *buf, size_t cap, int off)
{
    dialplan_pin_entry_t codes[DIALPLAN_MAX_PIN_ACTIONS];
    size_t used = 0;
    size_t n = list_code_entries(codes, true, &used);
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"hacodes\"><h2>Home Assistant codes</h2>"
        "<p class=\"hint\">A code that does nothing on the board except play the OK tone and "
        "tell Home Assistant it was dialed (the <b>dial</b> event, over MQTT or the webhook "
        "on this tab). Turn on a light, start a scene, open the garage. Works on "
        "every board.</p>");
    if (n) {
        off = appendf(buf, cap, off, "<table class=\"table\"><tr><th>Code</th><th>Note</th><th></th></tr>");
        for (size_t i = 0; i < n; i++) {
            char desc_esc[40 * 6];
            html_escape(codes[i].desc, desc_esc, sizeof(desc_esc));
            off = appendf(buf, cap, off,
                "<tr><td><b>%s</b></td><td>%s</td><td>"
                "<form method=\"POST\" action=\"/pin_action_test/%s\" style=\"display:inline\">"
                "<button type=\"submit\" title=\"Send the dial event now\">Test</button></form> "
                "<form method=\"POST\" action=\"/pin_action_delete/%s\" style=\"display:inline\" "
                "onsubmit=\"return confirm('Remove dial code %s?')\">"
                "<button type=\"submit\" class=\"danger\">Remove</button></form></td></tr>",
                codes[i].code, desc_esc, codes[i].code, codes[i].code, codes[i].code);
        }
        off = appendf(buf, cap, off, "</table>");
    }
    if (used < DIALPLAN_MAX_PIN_ACTIONS) {
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/ha_code_set\" class=\"settings-form\">"
            "<label>Dial code (2&ndash;10 digits, * or #; spaces and dashes are ignored) <input name=\"code\" inputmode=\"tel\" "
            "pattern=\"[0-9*# \\(\\)\\-]{2,16}\" maxlength=\"16\" required></label>"
            "<label>Note <input name=\"desc\" maxlength=\"39\" placeholder=\"e.g. porch light\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Add</button></div></form>");
    } else {
        off = appendf(buf, cap, off, "<p class=\"hint\">All %d slots are in use (pin outputs and "
                      "Home Assistant codes share them).</p>", DIALPLAN_MAX_PIN_ACTIONS);
    }
    return appendf(buf, cap, off, "</div>");
}

/* Is a dial code's audio file on the board, and does it look playable? Looks
 * the same way telephony's play_clip_any_ext() does: the name, or the same
 * name with .wav/.mp3 swapped. `actual` gets the file found (what plays);
 * `info` a short description: length and size, or what's wrong; `convert` is set
 * when it isn't the format uploads are stored in (8 kHz mono mu-law WAV). */
typedef enum { CLIP_FILE_OK = 0, CLIP_FILE_MISSING, CLIP_FILE_BAD } clip_file_state_t;

static clip_file_state_t clip_file_check(const char *name, char *actual, size_t actual_len,
                                         char *info, size_t info_len, bool *convert)
{
    snprintf(actual, actual_len, "%s", name);
    *convert = true;
    storage_reader_t r;
    esp_err_t err = storage_read_open(actual, &r);
    size_t n = strlen(name);
    if (err != ESP_OK && n >= 5 && n < STORAGE_MAX_NAME) {
        char alt[STORAGE_MAX_NAME];
        memcpy(alt, name, n + 1);
        if (!strcasecmp(alt + n - 4, ".mp3"))      memcpy(alt + n - 4, ".wav", 4);
        else if (!strcasecmp(alt + n - 4, ".wav")) memcpy(alt + n - 4, ".mp3", 4);
        else alt[0] = '\0';
        if (alt[0] && storage_read_open(alt, &r) == ESP_OK) {
            snprintf(actual, actual_len, "%s", alt);
            err = ESP_OK;
        }
    }
    if (err != ESP_OK) {
        snprintf(info, info_len, "not on this board");
        return CLIP_FILE_MISSING;
    }
    size_t size = storage_read_size(&r);
    uint8_t *head = malloc(4096);
    size_t got = head ? storage_read_chunk(&r, head, 4096) : 0;
    storage_read_close(&r);
    clip_file_state_t st = CLIP_FILE_BAD;
    size_t an = strlen(actual);
    bool is_mp3 = an > 4 && !strcasecmp(actual + an - 4, ".mp3");
    if (!head) {
        snprintf(info, info_len, "no memory to check it");
    } else if (size == 0 || got == 0) {
        snprintf(info, info_len, "the file is empty");
    } else if (is_mp3) {
        bool ok = got >= 3 && ((head[0] == 'I' && head[1] == 'D' && head[2] == '3') ||
                               (head[0] == 0xFF && (head[1] & 0xE0) == 0xE0));
        if (ok) { snprintf(info, info_len, "MP3, %u KB: may not play when memory is low (edit, Convert file)", (unsigned)((size + 512) / 1024)); st = CLIP_FILE_OK; }
        else    snprintf(info, info_len, "not a valid MP3 file");
    } else {
        audio_wav_info_t wav;
        if (audio_wav_parse(head, got, &wav) && wav.sample_rate && wav.channels &&
            wav.bits_per_sample >= 8 && wav.data_bytes) {
            *convert = !(wav.audio_format == 7 && wav.channels == 1 && wav.sample_rate == 8000);
            double secs = (double)wav.data_bytes /
                          ((double)wav.sample_rate * wav.channels * (wav.bits_per_sample / 8));
            if (secs >= 60.0) snprintf(info, info_len, "%u:%02u, %u KB", (unsigned)(secs / 60),
                                       (unsigned)secs % 60, (unsigned)((size + 512) / 1024));
            else              snprintf(info, info_len, "%.1f s, %u KB", secs, (unsigned)((size + 512) / 1024));
            st = CLIP_FILE_OK;
        } else {
            snprintf(info, info_len, "not a valid WAV file");
        }
    }
    free(head);
    return st;
}

/* Settings -> Dial Codes: every code on one full-width table, one short row
 * each (clips you added first, then the built-in ones), so a long list stays
 * readable. Editing happens in one pop-up (DC_JS): code, description, the file
 * a clip plays, uploading a new one to internal flash or the microSD card, and
 * removing. The last row adds a code.
 *
 * Uploads are converted in the browser first (dcConv): it decodes whatever it's
 * given (MP3, OGG, M4A, a video's sound), mixes to mono, resamples to 8 kHz and
 * makes a mu-law WAV, 8 KB a second. No library and no internet needed. The board
 * can still play an MP3 it already has, but that takes a 28 KB block of memory it
 * often doesn't have (three of four boards on 2026-12-25), so new ones aren't made.
 * "Convert" does the same for a file already on the board. */
static const char DC_JS[] =
    "var dcCur,dcA,dcMade,dcBusy;"
    "function dcG(i){return document.getElementById(i);}"
    "function dcPlay(b){if(!dcA)dcA=new Audio();var on=b.classList.contains('playing');"
    "document.querySelectorAll('.dcplay.playing').forEach(function(x){x.classList.remove('playing');x.innerHTML='&#9654;';});"
    "dcA.pause();if(on)return;function off(){b.classList.remove('playing');b.innerHTML='&#9654;';}"
    "dcA.src=b.dataset.src;b.classList.add('playing');b.innerHTML='&#9632;';dcA.onended=off;"
    /* AbortError: another clip was started, or this one stopped, before it loaded. */
    "var p=dcA.play();if(p)p.catch(function(e){if(e.name=='AbortError')return;off();dcNote('This browser could not play that clip ('+e.name+').');});}"
    "function dcNote(t){var n=dcG('dcnote');n.textContent=t;n.style.display=t?'':'none';}"
    /* What an upload became, shown above the table once the page has reloaded. */
    "function dcDone(){window.onbeforeunload=null;try{if(dcMade)sessionStorage.setItem('dcnote',dcMade);}catch(e){}location.reload();}"
    "function dcTold(){try{var t=sessionStorage.getItem('dcnote');if(t){sessionStorage.removeItem('dcnote');dcNote(t);"
    "dcG('dcnote').scrollIntoView({block:'center'});}}catch(e){}}"
    "function dcEdit(b){var d=b.dataset,clip=d.kind=='clip',key=d.kind=='key';dcCur=d;"
    "dcG('dct').textContent=clip?'Dial code '+d.code:key?'During a call: '+d.desc:'Built-in: '+d.desc;"
    "dcG('dccode').value=d.code;dcG('dcclip').style.display=clip?'':'none';"
    "dcG('dcfixnote').style.display=clip?'none':'';"
    "dcG('dcfixnote').textContent=key?'One key: 0-9, * or #. Clear the box to put the original key back.':"
    "'2\u201310 digits, * or #. Clear the box to put the original code back.';"
    "dcG('dcrm').style.display=clip&&d.builtin!='1'?'':'none';"
    "dcG('dcshr').style.display=clip&&d.conv=='1'&&(d.where=='flash'||d.where=='sd')?'':'none';"
    "if(clip){dcG('dcdesc').value=d.desc;dcG('dcfile').value=d.file;dcG('dcup').value='';}"
    "dcG('dcmsg').textContent='';dcG('dcdlg').showModal();}"
    "function dcChk(r){if(!r.ok)return r.text().then(function(t){throw new Error(t||r.status);});}"
    "function dcPost(u,o){return fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:new URLSearchParams(o).toString()}).then(dcChk);}"
    /* Sent in 16 KB pieces: storage that has slowed down (11 KB/s seen) takes minutes for a long
     * clip, and Safari gives up on a request after 60 s ("Load failed", 2026-12-25). The one web
     * server also answers others between pieces: with 64 KB ones, status requests that had timed
     * out piled up and took the free memory to 2 KB. A failed upload removes what was sent. */
    "function dcUp(bl,name,dest,m){var at=0,n=bl.size,bad=0,sz=16384,u='/media/'+encodeURIComponent(name);"
    "function say(t){m.textContent='Uploading '+Math.round(n/1024)+' KB: '+Math.floor(at*100/n)+'%. '+t;}"
    /* The board didn't answer (a restart, Wi-Fi, its web server paused): try again for about a
     * minute. If the piece did arrive, the board answers 409 with the length it has. */
    "function again(){if(++bad>30)throw new Error('the board stopped answering. Try again');"
    "say('The board is busy; carrying on in a moment...');"
    "return new Promise(function(ok){setTimeout(ok,2000);}).then(go);}"
    "function go(){if(at>=n)return;if(!bad)say('Keep this page open.');var t0=Date.now(),s=sz;"
    "return fetch(u+'?dest='+dest+'&at='+at+'&total='+n,{method:'POST',body:bl.slice(at,at+s)}).then(function(r){"
    /* Smaller pieces when the storage is slow, so the board gets to its other work more often. */
    "if(r.ok){at+=s;bad=0;var ms=Date.now()-t0;sz=ms>1500?Math.max(4096,s/2):ms<500?Math.min(16384,s*2):s;return go();}"
    "if(r.status>=500||r.status==408){sz=4096;return again();}"
    "return r.text().then(function(t){return [t];},function(){return null;}).then(function(t){if(!t)return again();"
    "if(r.status==409&&++bad<=30){at=Math.min(+t[0]||0,n);return go();}throw new Error(t[0]||r.status);});},again);}"
    "return Promise.resolve().then(go).catch(function(e){if(!at)throw e;"
    "return dcDel(name).then(function(){throw e;});});}"
    "function dcDel(name){return fetch('/media_delete/'+encodeURIComponent(name),{method:'POST'}).catch(function(){});}"
    "function dcStart(){dcBusy=1;dcMade='';window.onbeforeunload=function(){return '';};}"
    "function dcFail(m){return function(e){dcBusy=0;window.onbeforeunload=null;m.textContent='Failed: '+e.message;};}"
    "function dcRender(buf,rate){var C=window.OfflineAudioContext||window.webkitOfflineAudioContext;"
    "var c=new C(1,Math.max(1,Math.ceil(buf.duration*rate)),rate),s=c.createBufferSource();"
    "s.buffer=buf;s.connect(c.destination);s.start();return c.startRendering();}"
    /* 16-bit sample -> G.711 mu-law byte, as g711.h's ulaw_encode(). */
    "function dcUlaw(v){var s=v<0?128:0,e=7,m;v=Math.min(Math.abs(v),32635)+132;"
    "for(m=16384;!(v&m)&&e>0;m>>=1)e--;return ~(s|e<<4|v>>e+3&15)&255;}"
    /* Already an 8 kHz mono mu-law WAV (one made here): converting again would only lose quality. */
    "function dcIsU(ab){var d=new DataView(ab);return ab.byteLength>44&&d.getUint32(0)==0x52494646&&d.getUint32(12)==0x666d7420"
    "&&d.getUint16(20,true)==7&&d.getUint16(22,true)==1&&d.getUint32(24,true)==8000;}"
    "function dcConv(f){var ac;return f.arrayBuffer().then(function(ab){if(dcIsU(ab))return f;"
    "var C=window.AudioContext||window.webkitAudioContext;ac=new C();"
    "return new Promise(function(ok,no){ac.decodeAudioData(ab,ok,no);})"
    ".then(function(buf){try{return dcRender(buf,8000).then(function(o){return o.getChannelData(0);});}"
    "catch(e){return dcRender(buf,16000).then(function(o){var a=o.getChannelData(0),b=new Float32Array(a.length>>1);"
    "for(var i=0;i<b.length;i++)b[i]=(a[2*i]+a[2*i+1])/2;return b;});}})"
    ".then(function(x){var pk=0,i,n=x.length,o=new Uint8Array(44+n+(n&1)),d=new DataView(o.buffer);"
    "for(i=0;i<n;i++){var v=Math.abs(x[i]);if(v>pk)pk=v;}var g=pk>0?0.9/pk:1;"
    "[[0,'RIFF'],[8,'WAVE'],[12,'fmt '],[36,'data']].forEach(function(t){for(var k=0;k<4;k++)o[t[0]+k]=t[1].charCodeAt(k);});"
    "d.setUint32(4,o.length-8,true);d.setUint32(16,16,true);d.setUint16(20,7,true);d.setUint16(22,1,true);"
    "d.setUint32(24,8000,true);d.setUint32(28,8000,true);d.setUint16(32,1,true);d.setUint16(34,8,true);d.setUint32(40,n,true);"
    "for(i=0;i<n;i++)o[44+i]=dcUlaw(Math.round(x[i]*g*32767));"
    "return new Blob([o],{type:'audio/wav'});});})"
    ".then(function(b){if(ac&&ac.close)ac.close();return b;},function(e){if(ac&&ac.close)ac.close();"
    "if(window.console)console.log('convert failed',e);throw new Error('this browser can\\'t read that audio file. Try an MP3 or WAV');})"
    ".then(function(b){if(b.size>2097152)throw new Error('too long: '+Math.round(b.size/8000)+' seconds, and 260 is the most');return b;});}"
    "function dcPrep(f,base,m){m.textContent='Converting...';"
    "return dcConv(f).then(function(b){"
    "dcSaid(f.name,b);return {blob:b,name:base+'.wav'};});}"
    "function dcSaid(from,b){var s=Math.round(b.size/8000);"
    "dcMade=from+': converted to WAV ('+Math.floor(s/60)+':'+('0'+s%60).slice(-2)+', '+Math.round(b.size/1024)+' KB).';}"
    "function dcShared(d){return Array.prototype.some.call(document.querySelectorAll('[data-kind=clip]'),"
    "function(b){return b.dataset.code!=d.code&&b.dataset.file==d.file;});}"
    "function dcAfter(d,code,desc,file,up){var q=Promise.resolve();"
    "if(desc!=d.desc)q=q.then(function(){return dcPost('/dialcode_set_desc',{code:d.code,desc:desc});});"
    "if(file!=d.file){q=q.then(function(){return dcPost('/dialcode_set_file',{code:d.code,file:file});});"
    "if(up&&!dcShared(d))q=q.then(function(){return dcDel(d.file);});}"
    "if(code!=d.code)q=q.then(function(){return dcPost('/dialcode_set_code',{old_code:d.code,new_code:code});});"
    "return q;}"
    "function dcBase(n){return n.replace(/\\.[^.]*$/,'');}"
    "function dcSave(){if(dcBusy)return;dcStart();var d=dcCur,m=dcG('dcmsg'),code=dcG('dccode').value.trim(),p;"
    "if(d.kind=='key'){m.textContent='Saving...';p=dcPost('/fx_key_set',{fx:d.fx,key:code});}"
    "else if(d.kind!='clip'){m.textContent='Saving...';p=dcPost('/fixed_code_set',{def:d.def,new_code:code});}"
    "else{var desc=dcG('dcdesc').value,file=dcG('dcfile').value.trim(),f=dcG('dcup').files[0],"
    "dest=document.querySelector('input[name=clipdest]:checked').value;"
    "if(f)p=dcPrep(f,dcBase(file||d.file),m).then(function(u){file=u.name;dcMade+=' Dial code '+code+' plays it, saved as '+file+'.';return dcUp(u.blob,u.name,dest,m);});"
    "else{m.textContent='Saving...';p=Promise.resolve();}"
    "p=p.then(function(){return dcAfter(d,code,desc,file,!!f);});}"
    "p.then(function(){dcDone();}).catch(dcFail(m));}"
    /* The name another clip's file has already: song.mp3 must not become a song.wav that a second code plays. */
    "function dcFree(n,d){while(n!=d.file&&Array.prototype.some.call(document.querySelectorAll('#audiofiles option'),"
    "function(o){return o.value==n;}))n=dcBase(n).slice(0,23)+'_'+Math.floor(Math.random()*1000)+'.wav';return n;}"
    "function dcConvNow(){if(dcBusy)return;dcStart();var d=dcCur,m=dcG('dcmsg'),old=0;m.textContent='Converting...';"
    "fetch('/media/'+encodeURIComponent(d.file)+'?inline=1').then(function(r){if(!r.ok)throw new Error('could not read the file');return r.blob();})"
    ".then(function(b){old=b.size;return dcConv(new File([b],d.file));})"
    ".then(function(b){if(/\\.wav$/i.test(d.file)&&b.size>=old)throw new Error('nothing to do: it is already in the board\\'s own format');"
    "var name=dcFree(dcBase(d.file)+'.wav',d);"
    "dcSaid(d.file,b);dcMade+=' Saved as '+name+'.';return dcUp(b,name,d.where=='sd'?'sd':'flash',m).then(function(){return dcAfter(d,d.code,d.desc,name,true);});})"
    ".then(function(){dcDone();}).catch(dcFail(m));}"
    /* Saves on click, so say so beside the box: "Saved" for 2 s, or put it back and say why. */
    "function ppFree(c){var m=c.nextSibling;if(!m||!m.className||m.className!=='ppfm'){m=document.createElement('span');m.className='ppfm';"
    "m.style.cssText='font-size:.8em;margin-left:4px;opacity:.75';c.parentNode.insertBefore(m,c.nextSibling);}"
    "function done(ok){m.textContent=ok?'Saved':'Not saved';clearTimeout(m.t);m.t=setTimeout(function(){m.textContent='';},ok?2000:5000);}"
    "m.textContent='...';fetch('/payphone_free_set',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'code='+encodeURIComponent(c.dataset.code)+'&free='+(c.checked?1:0)})"
    ".then(function(r){if(!r.ok){c.checked=!c.checked;}done(r.ok);}).catch(function(){c.checked=!c.checked;done(false);});}"
    "function dcAdd(fm){var f=fm.elements.file.files[0],m=dcG('dcaddmsg'),c=fm.elements.new_code.value,name;if(!f||dcBusy)return false;"
    "dcStart();m.textContent='Checking...';"
    /* No file yet: only asks whether the code can be used, before a long upload. */
    "dcPost('/dialcode_add',{new_code:c}).then(function(){return dcPrep(f,'',m);}).then(function(u){"
    "name=dcFree(dcBase(f.name).replace(/[^A-Za-z0-9_-]/g,'_').slice(0,27)+'.wav',{});"
    "dcMade+=' Dial code '+c+' plays it, saved as '+name+'.';return dcUp(u.blob,name,'flash',m);})"
    ".then(function(){return dcPost('/dialcode_add',{new_code:c,desc:fm.elements.desc.value,file:name})"
    ".catch(function(e){return dcDel(name).then(function(){throw e;});});})"
    ".then(function(){dcDone();}).catch(dcFail(m));return false;}"
    /* The operator message's form (append_operator_tab()), same conversion. */
    "function dcOper(fm){var f=fm.elements.file.files[0],m=dcG('opmsg');if(!f||dcBusy)return false;dcStart();"
    "dcPrep(f,'operator',m).then(function(u){return dcUp(u.blob,'operator.wav','flash',m);})"
    ".then(function(){dcDone();}).catch(dcFail(m));return false;}"
    "function dcRemove(){if(!confirm('Remove dial code '+dcCur.code+'?'))return;"
    "dcPost('/dialcode_delete/'+encodeURIComponent(dcCur.code),{}).then(function(){location.reload();})"
    ".catch(function(e){dcG('dcmsg').textContent='Failed: '+e.message;});}";

/* The "Free" cell of a dial-code row (payphone features on): a tick to run this code with no coin.
 * `show` false (calls to the other line always cost) leaves it empty. */
static const char *free_cell(char *out, size_t n, const char *code, bool ppfree, bool show, bool allfree)
{
    char digits[20];
    size_t k = 0;
    for (const char *c = code; *c && k < sizeof(digits) - 1; c++)
        if ((*c >= '0' && *c <= '9') || *c == '*' || *c == '#') digits[k++] = *c;
    digits[k] = '\0';
    if (!ppfree) out[0] = '\0';
    else if (!show || !digits[0]) snprintf(out, n, "<td></td>");
    else snprintf(out, n, "<td class=\"free\"><input type=\"checkbox\" data-code=\"%s\"%s%s "
                  "title=\"%s\" onchange=\"ppFree(this)\"></td>", digits,
                  (allfree || payphone_code_listed(digits)) ? " checked" : "", allfree ? " disabled" : "",
                  allfree ? "All codes are free (Settings -> Payphone)" : "Runs without a coin");
    return out;
}

static int append_dialcodes_tab(char *buf, size_t cap, int off)
{
    dialplan_clip_entry_t *clips = malloc(DIALPLAN_MAX_CLIP_ENTRIES * sizeof(*clips));
    dialplan_fixed_info_t *fx = malloc(32 * sizeof(*fx));
    if (!clips || !fx) {
        free(clips);
        free(fx);
        return appendf(buf, cap, off, "<div class=\"card wide\"><h2>Dial codes</h2>"
                                      "<p>Not enough memory to list them.</p></div>");
    }
    size_t nclips = dialplan_list_clip_entries(clips, DIALPLAN_MAX_CLIP_ENTRIES);
    size_t nfx = dialplan_list_fixed(fx, 32);
    int lines = board_hw_config_get().num_lines;
    bool ppfree = payphone_enabled();            /* payphone features on: a Free column */
    bool allfree = ppfree && payphone_cfg().codes_free;
    int ncol = ppfree ? 6 : 5;
    char fc[260];

    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"builtin\"><h2>%s</h2><script>%s</script>"
        "<p class=\"hint\">%s</p>",
        i18n_str("dialcodes.title_all", "Dial codes"), DC_JS,
        i18n_str("dialcodes.hint_table",
                 "Everything the phone answers to. &#9654; plays a clip here; <b>edit</b> changes "
                 "a code, its description or its audio. A code is kept even if its file is missing "
                 "or can't be read. Removed codes that came with the board come back after a "
                 "factory reset."));

    off = appendf(buf, cap, off, "<p id=\"dcnote\" class=\"warn-text\" style=\"display:none\"></p>"
                                 "<script>dcTold();</script>");

    /* Lines that send numbers to the server (server numbers first, DISA):
     * these codes are only reachable through the line's local codes prefix. */
    for (int l = 0; l < lines && l < 2; l++) {
        voip_pt_cfg_t pt = voip_pt_get(l);
        if (pt.mode == VOIP_DIAL_LOCAL || !voip_is_enabled() || payphone_on_line(l)) continue;
        if (pt.escape[0]) {
            off = appendf(buf, cap, off,
                "<p class=\"warn-text\">Line %d sends dialed numbers to the server. Dial <b>%s</b> "
                "first to use these codes.</p>", l + 1, pt.escape);
        } else {
            off = appendf(buf, cap, off,
                "<p class=\"warn-text\">Line %d sends dialed numbers to the server, so these codes "
                "can't be dialed from it. Set a local codes prefix under "
                "<a href=\"/settings?tab=voip#dialmode\">Settings &rarr; VOIP &rarr; Dialing mode</a> "
                "to reach them.</p>", l + 1);
        }
    }

    /* Names of the audio files on the board, to pick from in the edit box. */
    {
        storage_entry_t *names = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
        off = appendf(buf, cap, off, "<datalist id=\"audiofiles\">");
        if (names) {
            size_t nn = storage_list(names, STORAGE_LIST_MAX);
            size_t nb = storage_list_bundled(names + nn, STORAGE_LIST_MAX - nn);
            for (size_t i = 0; i < nn + nb; i++) {
                size_t l = strlen(names[i].name);
                if (l < 5 || (strcasecmp(names[i].name + l - 4, ".wav") && strcasecmp(names[i].name + l - 4, ".mp3"))) continue;
                bool dup = false;
                for (size_t k = 0; k < i && !dup; k++) dup = strcmp(names[k].name, names[i].name) == 0;
                if (dup) continue;
                char en[STORAGE_MAX_NAME * 6];
                html_escape(names[i].name, en, sizeof(en));
                off = appendf(buf, cap, off, "<option value=\"%s\">", en);
            }
            free(names);
        }
        off = appendf(buf, cap, off, "</datalist>");
    }

    off = appendf(buf, cap, off,
        "<table class=\"dctable\"><thead><tr><th>Code</th><th>What it does</th><th>Audio</th>"
        "<th class=\"size\">Size</th>%s<th></th></tr></thead><tbody>"
        "<tr class=\"grp\"><td colspan=\"%d\">%s (%u)</td></tr>",
        ppfree ? "<th title=\"Needs no coin on a payphone. Saves as soon as you tick it.\">Free</th>" : "", ncol,
        i18n_str("dialcodes.group_clips", "Audio clips"), (unsigned)nclips);

    uint64_t used_int = 0, used_sd = 0;
    for (size_t i = 0; i < nclips && (size_t)off < cap; i++) {
        char edesc[64 * 6], fname_h[sizeof(clips[i].filename) * 6];
        html_escape(clips[i].desc, edesc, sizeof(edesc));
        html_escape(clips[i].filename, fname_h, sizeof(fname_h));
        char actual[STORAGE_MAX_NAME], info[96], actual_h[STORAGE_MAX_NAME * 6], info_h[96 * 6];
        bool convert;
        clip_file_state_t fs = clip_file_check(clips[i].filename, actual, sizeof(actual),
                                               info, sizeof(info), &convert);
        html_escape(actual, actual_h, sizeof(actual_h));
        html_escape(info, info_h, sizeof(info_h));
        off = appendf(buf, cap, off,
            "<tr><td class=\"code\">%s</td><td class=\"desc\">%s</td><td class=\"audio\">",
            clips[i].code, edesc[0] ? edesc : "&mdash;");
        if (fs == CLIP_FILE_OK) {
            char actual_u[STORAGE_MAX_NAME * 3];
            url_encode_path(actual, actual_u, sizeof(actual_u));
            off = appendf(buf, cap, off,
                "<button type=\"button\" class=\"dcplay\" title=\"Play\" data-src=\"/media/%s?inline=1\" "
                "onclick=\"dcPlay(this)\">&#9654;</button> "
                "<span class=\"fn\" title=\"%s\">%s</span>",
                actual_u, info_h, actual_h);
        } else {
            off = appendf(buf, cap, off,
                "<span class=\"pill off\">%s</span> <span class=\"fn\" title=\"%s\">%s</span>",
                fs == CLIP_FILE_MISSING ? "file missing" : "can't be played", info_h, fname_h);
        }
        /* Size and where it lives; a file two codes share counts once. */
        storage_where_t wh;
        {
            size_t fsz = 0;
            wh = fs == CLIP_FILE_MISSING ? STORAGE_WHERE_NONE : storage_where(actual, &fsz);
            bool counted = false;
            for (size_t k = 0; k < i && !counted; k++) counted = !strcmp(clips[k].filename, clips[i].filename);
            if (!counted && wh == STORAGE_WHERE_INTERNAL) used_int += fsz;
            if (!counted && wh == STORAGE_WHERE_SD) used_sd += fsz;
            char sz[16];
            off = appendf(buf, cap, off, "</td><td class=\"size\">");
            if (wh == STORAGE_WHERE_INTERNAL || wh == STORAGE_WHERE_SD)
                off = appendf(buf, cap, off, "%s <span class=\"fn\">%s</span>",
                              fmt_bytes(fsz, sz, sizeof(sz)), wh == STORAGE_WHERE_SD ? "microSD" : "flash");
            else if (wh == STORAGE_WHERE_BUNDLED)
                off = appendf(buf, cap, off, "<span class=\"fn\" title=\"Part of the firmware: uses no "
                              "storage space\">built in</span>");
        }
        off = appendf(buf, cap, off,
            "</td>%s<td class=\"act\"><button type=\"button\" onclick=\"dcEdit(this)\" data-kind=\"clip\" "
            "data-code=\"%s\" data-desc=\"%s\" data-file=\"%s\" data-builtin=\"%d\" data-conv=\"%d\" data-where=\"%s\">%s</button></td></tr>",
            free_cell(fc, sizeof(fc), clips[i].code, ppfree, true, allfree), clips[i].code, edesc, fname_h, clips[i].builtin ? 1 : 0, convert ? 1 : 0,
            wh == STORAGE_WHERE_SD ? "sd" : wh == STORAGE_WHERE_INTERNAL ? "flash" :
            wh == STORAGE_WHERE_BUNDLED ? "builtin" : "",
            i18n_str("dialcodes.edit", "edit"));
    }

    /* The add row: the same columns, blank. The inputs belong to the form in
     * the last cell (form="dcadd"), since a form can't wrap table cells. */
    off = appendf(buf, cap, off,
        "<tr class=\"addrow\">"
        "<td class=\"code\"><input name=\"new_code\" form=\"dcadd\" placeholder=\"%s\" title=\"%s\" "
        "pattern=\"[0-9*# \\(\\)\\-]{2,16}\" maxlength=\"16\" size=\"10\" required></td>"
        "<td class=\"desc\"><input name=\"desc\" form=\"dcadd\" maxlength=\"63\" placeholder=\"%s\"></td>"
        "<td class=\"audio\"><input type=\"file\" name=\"file\" form=\"dcadd\" "
        "accept=\"audio/*,video/*,.wav,.mp3\" "
        "required title=\"%s\"><div id=\"dcaddmsg\" class=\"fn\"></div></td><td class=\"size\"></td>%s"
        "<td class=\"act\"><form id=\"dcadd\" method=\"POST\" action=\"/dialcode_upload\" "
        "enctype=\"multipart/form-data\" onsubmit=\"return dcAdd(this)\"><button type=\"submit\" class=\"primary\">%s</button></form></td>"
        "</tr>",
        i18n_str("dialcodes.new_code_short", "New code"),
        i18n_str("dialcodes.new_code_label", "New code (2-10 digits, * or #; spaces and dashes are ignored)"),
        i18n_str("dialcodes.desc_short", "Description"),
        i18n_str("dialcodes.audio_label", "Any audio file (MP3, OGG, WAV, a video's sound), up to 4 minutes 20 seconds: "
                 "this browser converts it before uploading"),
        ppfree ? "<td></td>" : "",
        i18n_str("dialcodes.add", "Add"));

    /* What the clips take up, and what's left, on each place they can live. */
    {
        char a[16], b[16], c[16], d[16];
        off = appendf(buf, cap, off,
            "<tr class=\"sum\"><td colspan=\"%d\">Clips use <b>%s</b> of internal flash (%s free)",
            ncol, fmt_bytes(used_int, a, sizeof(a)), fmt_bytes(storage_free_bytes_internal(), b, sizeof(b)));
        if (storage_sd_present()) {
            uint64_t cap_sd = storage_cap_bytes_sd(), u_sd = storage_used_bytes_sd();
            off = appendf(buf, cap, off, " and <b>%s</b> of the microSD card (%s free)",
                          fmt_bytes(used_sd, c, sizeof(c)),
                          fmt_bytes(cap_sd > u_sd ? cap_sd - u_sd : 0, d, sizeof(d)));
        }
        off = appendf(buf, cap, off,
            ". Built-in clips are part of the firmware and use none. New uploads take 8&nbsp;kB a second "
            "(half a minute: 240&nbsp;kB). An old MP3 can fail to play when the board is short of memory: "
            "<b>edit</b> &rarr; <b>Convert file</b> fixes it.</td></tr>");
    }
    off = appendf(buf, cap, off, "<tr class=\"grp\"><td colspan=\"%d\">%s</td></tr>",
                  ncol, i18n_str("dialcodes.group_builtin", "Built-in"));
    /* A built-in this board can't use right now still holds its code (so a new
     * code or the SIP prefix can't take it), so it can always be edited. */
    for (size_t i = 0; i < nfx && (size_t)off < cap; i++) {
        const char *note = "";
        bool usable = fx[i].available;
        bool weather = !strcmp(fx[i].info.default_code, "1212");
        if (!fx[i].available && weather) note = "off: set it up in Weather report below";
        else if (!fx[i].available && lines < 2) note = "calls this board's other phone: needs a two-line board";
        else if (!fx[i].available) note = "not available on this board";
        else if (!fx[i].info.implemented) note = "not working yet";
        bool changed = strcmp(fx[i].info.code, fx[i].info.default_code) != 0;
        char was[48] = "";
        if (changed) snprintf(was, sizeof(was), " (was %s)", fx[i].info.default_code);
        char edesc[64 * 6];
        html_escape(fx[i].info.desc, edesc, sizeof(edesc));
        off = appendf(buf, cap, off,
            "<tr%s><td class=\"code\">%s<span class=\"fn\">%s</span></td><td class=\"desc\">%s</td>"
            "<td class=\"audio\">%s%s%s</td><td class=\"size\"></td>%s"
            "<td class=\"act\"><button type=\"button\" onclick=\"dcEdit(this)\" data-kind=\"fix\" "
            "data-def=\"%s\" data-code=\"%s\" data-desc=\"%s\"%s>%s</button></td></tr>",
            usable ? "" : " class=\"muted\"",
            fx[i].info.code, was, edesc,
            note[0] ? "<span class=\"fn\">" : "", note, note[0] ? "</span>" : "",
            free_cell(fc, sizeof(fc), fx[i].info.code, ppfree, fx[i].info.group != DIALPLAN_GROUP_CALLS, allfree),
            fx[i].info.default_code, fx[i].info.code, edesc, "",
            i18n_str("dialcodes.edit", "edit"));
    }

    /* In-call voice effect keys: one key, pressed during any call. */
    {
        telephony_fx_key_t keys[TEL_FX_KEYED];
        telephony_fx_keys(keys);
        bool fx_on = board_voice_fx_enabled_get();
        off = appendf(buf, cap, off, "<tr class=\"grp\"><td colspan=\"%d\">%s</td></tr>",
                      ncol, i18n_str("dialcodes.group_incall", "During any call (two phones on this board, or over Wi-Fi)"));
        for (int i = 0; i < TEL_FX_KEYED && (size_t)off < cap; i++) {
            char desc[48], was[16] = "";
            if (keys[i].fx == VOICE_FX_NONE) snprintf(desc, sizeof(desc), "Back to your normal voice");
            else snprintf(desc, sizeof(desc), "%c%s voice", toupper((unsigned char)voice_fx_name(keys[i].fx)[0]),
                          voice_fx_name(keys[i].fx) + 1);
            if (keys[i].key != keys[i].def) snprintf(was, sizeof(was), " (was %c)", keys[i].def);
            off = appendf(buf, cap, off,
                "<tr%s><td class=\"code\">%c<span class=\"fn\">%s</span></td><td class=\"desc\">%s</td>"
                "<td class=\"audio\">%s</td><td class=\"size\"></td>%s"
                "<td class=\"act\"><button type=\"button\" onclick=\"dcEdit(this)\" data-kind=\"key\" "
                "data-fx=\"%d\" data-code=\"%c\" data-desc=\"%s\">%s</button></td></tr>",
                fx_on ? "" : " class=\"muted\"", keys[i].key, was, desc,
                fx_on ? "" : "<span class=\"fn\">voice effects are off (Settings &rarr; Phone)</span>",
                ppfree ? "<td></td>" : "", keys[i].fx, keys[i].key, desc, i18n_str("dialcodes.edit", "edit"));
        }
    }
    off = appendf(buf, cap, off, "</tbody></table>");

    /* The edit pop-up, shared by every row. */
    bool sd_ok = storage_sd_present();
    off = appendf(buf, cap, off,
        "<dialog id=\"dcdlg\" class=\"dcdlg\"><h3 id=\"dct\"></h3>"
        "<form onsubmit=\"dcSave();return false\" class=\"settings-form\">"
        "<label>Code <input id=\"dccode\" pattern=\"[0-9*# \\(\\)\\-]{0,16}\" maxlength=\"16\"></label>"
        "<p id=\"dcfixnote\" class=\"hint\">2&ndash;10 digits, * or #. Clear the box to put the "
        "original code back.</p>"
        "<div id=\"dcclip\">"
        "<label>Description <input id=\"dcdesc\" maxlength=\"63\"></label>"
        "<label>Plays <input id=\"dcfile\" list=\"audiofiles\" maxlength=\"%d\" "
        "pattern=\"[A-Za-z0-9_.\\-]+\\.(wav|mp3|WAV|MP3)\" title=\"A .wav or .mp3 file on the board\"></label>"
        "<label>Or upload a new file <input type=\"file\" id=\"dcup\" accept=\"audio/*,video/*,.wav,.mp3\"></label>"
        "<p class=\"hint\">Any audio file (even a video's sound): up to 4&nbsp;minutes "
        "20&nbsp;seconds. This browser converts it to the board's own format (8&nbsp;kHz mono WAV) first; "
        "your original stays on your computer. It's saved under the name in the Plays box, as a .wav, "
        "not under your file's own name.</p>"
        "<p><label class=\"inline\"><input type=\"radio\" name=\"clipdest\" value=\"flash\" checked> "
        "Internal flash (stays with the board)</label><br>"
        "<label class=\"inline\"><input type=\"radio\" name=\"clipdest\" value=\"sd\"%s> microSD card%s</label></p>"
        "</div>"
        "<p id=\"dcmsg\" class=\"hint\"></p>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button> "
        "<button type=\"button\" onclick=\"dcG('dcdlg').close()\">Cancel</button> "
        "<button type=\"button\" id=\"dcshr\" onclick=\"dcConvNow()\" title=\"Convert the file on the "
        "board to its own format (8 kHz mono mu-law WAV), in this browser\">Convert file</button> "
        "<button type=\"button\" id=\"dcrm\" onclick=\"dcRemove()\">Remove code</button></div>"
        "</form></dialog></div>",
        STORAGE_MAX_NAME - 1, sd_ok ? "" : " disabled", sd_ok ? "" : " (no card inserted)");

    free(clips);
    free(fx);
    return off;
}

static int append_operator_tab(char *buf, size_t cap, int off,
                                dialplan_entry_info_t *entries, size_t n)
{
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>", i18n_str("operator.title", "Operator help"));
    for (size_t i = 0; i < n; i++) {
        if (strcmp(entries[i].default_code, "0") != 0) continue;
        off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    }
    off = append_prompt_field(buf, cap, off, "operator.wav", operator_default_text());
    off = appendf(buf, cap, off,
        "<p class=\"hint\">%s</p>"
        "<form method=\"POST\" action=\"/operator_upload\" enctype=\"multipart/form-data\" "
        "class=\"settings-form\" onsubmit=\"return dcOper(this)\">"
        "<label>%s <input type=\"file\" name=\"file\" accept=\"audio/*,video/*,.wav,.mp3\" required></label>"
        "<p class=\"hint\" id=\"opmsg\"></p>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form></div>",
        i18n_str("operator.upload_hint",
                 "Or upload audio directly below (converted automatically to 8kHz mono) — "
                 "either way replaces what plays."),
        i18n_str("operator.audio_label", "Replacement audio (any audio file)"),
        i18n_str("operator.upload_button", "Upload"));
    return off;
}

/* Shared VOIP setup-steps builder -- defined further down, near
 * voip_server_script_handler() (also used by GET /voip_instructions.txt). */
#define VOIP_INSTR_STEPS 4
#define VOIP_INSTR_STEP_LEN 200
static void build_voip_instructions(char steps[VOIP_INSTR_STEPS][VOIP_INSTR_STEP_LEN]);

/* Outcome of the last provisioner action, shown once at the top of the
 * Automatic setup section and then cleared. */
static char s_prov_cfg_msg[VOIP_PROV_MSG_LEN];          /* address / key test: shown under that form */
static bool s_prov_cfg_ok;
static char s_prov_line_msg[2][VOIP_PROV_MSG_LEN];      /* check / register / release: shown under that line */
static bool s_prov_line_ok[2];
static bool s_prov_line_override[2];                     /* after a Check: the box holds the checked number... */
static char s_prov_line_num[2][16];                      /* ...if it was free, otherwise empty */

/* A result line: a green tick or red cross, then the text. `id` is the anchor the
 * redirect after the button press jumps to, so the answer is on screen. */
static int append_prov_result(char *buf, size_t cap, int off, const char *id, bool ok, const char *msg)
{
    char esc[VOIP_PROV_MSG_LEN * 6];
    html_escape(msg, esc, sizeof(esc));
    return appendf(buf, cap, off,
        "<div class=\"statusrow\" id=\"%s\" style=\"justify-content:flex-start;gap:.6em\">"
        "<span class=\"pill %s\">%s</span><span>%s</span></div>",
        id, ok ? "on" : "off", ok ? "\xe2\x9c\x93" : "\xe2\x9c\x95", esc);
}

static bool all_digits(const char *s)
{
    if (!s[0]) return false;
    for (; *s; s++) if (*s < '0' || *s > '9') return false;
    return true;
}

/* What a line's number is for, shared by both setup sections. */
#define VOIP_NUMBER_TIP "This line's phone number on your SIP server, digits only. " \
    "Other phones on the server dial it as-is; another Analog Redial board dials its SIP " \
    "prefix first (555 unless changed: 5551005), so use 4 digits."

/* ---- Circles (a provisioner with circles on) ---- */
static char s_circle_msg[VOIP_PROV_MSG_LEN];
static bool s_circle_ok;

/* One row per number, like a phone book: "Max 555 4244 · maxphone" (the
 * line's name, then the board's), or the board's name alone if the line has
 * no name. This board's own rows use its saved names, so a change shows at once. */
static int append_circle_members(char *buf, size_t cap, int off, const cJSON *arr)
{
    off = appendf(buf, cap, off, "<ul class=\"hint\" style=\"margin:.2em 0 .6em\">");
    const cJSON *m;
    cJSON_ArrayForEach(m, arr) {
        const cJSON *n = cJSON_GetObjectItem(m, "n"), *lb = cJSON_GetObjectItem(m, "lb");
        char name[100];
        html_escape(cJSON_IsString(n) ? n->valuestring : "", name, sizeof(name));
        bool me = cJSON_IsTrue(cJSON_GetObjectItem(m, "me"));
        const char *mine = !me ? "" : (cJSON_IsFalse(cJSON_GetObjectItem(m, "l"))
                                       ? " (this board, hidden from the others)" : " (this board)");
        int shown = 0;
        const cJSON *num;
        cJSON_ArrayForEach(num, cJSON_GetObjectItem(m, "num")) {
            if (!cJSON_IsString(num)) continue;
            const char *label = "";
            if (me) {
                for (int l = 0; l < 2; l++)
                    if (!strcmp(voip_user(l), num->valuestring)) label = voip_prov_line_label(l);
            } else {
                const cJSON *x = cJSON_GetObjectItem(lb, num->valuestring);
                if (cJSON_IsString(x)) label = x->valuestring;
            }
            char elabel[160];
            html_escape(label, elabel, sizeof(elabel));
            if (elabel[0])
                off = appendf(buf, cap, off, "<li><b>%s</b> 555&nbsp;%s &middot; %s%s</li>",
                              elabel, num->valuestring, name, mine);
            else
                off = appendf(buf, cap, off, "<li><b>%s</b> 555&nbsp;%s%s</li>", name, num->valuestring, mine);
            shown++;
        }
        if (!shown) off = appendf(buf, cap, off, "<li><b>%s</b> no number yet%s</li>", name, mine);
    }
    return appendf(buf, cap, off, "</ul>");
}

/* Whether the others in a circle see this board. */
static int append_circle_me_form(char *buf, size_t cap, int off, const char *id, const cJSON *members)
{
    const cJSON *m, *mine = NULL;
    cJSON_ArrayForEach(m, members) if (cJSON_IsTrue(cJSON_GetObjectItem(m, "me"))) mine = m;
    bool listed = !mine || !cJSON_IsFalse(cJSON_GetObjectItem(mine, "l"));
    return appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/voip_circle\" class=\"settings-form\" style=\"margin:0 0 .8em\">"
        "<input type=\"hidden\" name=\"circle\" value=\"%s\">"
        "<input type=\"hidden\" name=\"action\" value=\"member\">"
        "<label class=\"check\" title=\"Unticked, the others don't see this board in their list. "
        "It can still call them, and they can still call its number if they know it.\">"
        "<input type=\"checkbox\" name=\"listed\" value=\"1\"%s onchange=\"this.form.submit()\"> "
        "Show this board's numbers to this circle</label>"
        "</form>", id, listed ? " checked" : "");
}

static int append_circles_section(char *buf, size_t cap, int off)
{
    off = appendf(buf, cap, off,
        "<h3 id=\"circles\">Circles</h3>"
        "<div class=\"twocols\"><div>"
        "<p class=\"hint\">On a server with circles, this board can call its household (boards set up "
        "with the same enrollment key) and the people in its circles, and nobody else. To add a friend: "
        "make a circle, press <b>Invite</b> and send them the code; they type it under <b>Join</b> on "
        "their own board. A code works once, for 7 days. Dial a member with 555 first.</p>"
        "<p class=\"hint\">The others see each line by its name (set next to its number above), and "
        "in each circle you can choose whether they see this board at all.</p>"
        "</div><div>"
        "<form method=\"POST\" action=\"/voip_circle\" class=\"settings-form\">"
        "<label title=\"A name the members will see, e.g. Family or Phone club\">New circle "
        "<input name=\"name\" maxlength=\"24\" placeholder=\"e.g. Family\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" name=\"action\" value=\"create\">Create</button></div>"
        "</form>"
        "<form method=\"POST\" action=\"/voip_circle\" class=\"settings-form\">"
        "<label title=\"The code someone in a circle sent you\">Invite code "
        "<input name=\"code\" maxlength=\"12\" placeholder=\"ABCD-2345\" autocomplete=\"off\" "
        "style=\"text-transform:uppercase\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" name=\"action\" value=\"join\">Join</button>"
        "<button type=\"submit\" name=\"action\" value=\"refresh\" formnovalidate "
        "title=\"Ask the server for the current members\">Refresh</button></div>"
        "</form>");
    if (s_circle_msg[0]) {
        off = append_prov_result(buf, cap, off, "circlemsg", s_circle_ok, s_circle_msg);
    }
    off = appendf(buf, cap, off, "</div></div>");

    char *txt = voip_prov_circles_load();
    cJSON *j = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    if (!j) {
        return appendf(buf, cap, off, "<p class=\"hint\">Not loaded yet: press Refresh.</p>");
    }
    off = appendf(buf, cap, off, "<div class=\"twocols\"><div>"
                                 "<p style=\"margin:.4em 0 0\"><b>Household</b></p>");
    off = append_circle_members(buf, cap, off, cJSON_GetObjectItem(j, "h"));
    off = appendf(buf, cap, off, "</div><div>");
    if (cJSON_GetArraySize(cJSON_GetObjectItem(j, "c")) == 0)
        off = appendf(buf, cap, off, "<p class=\"hint\">Not in any circle yet.</p>");
    const cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(j, "c")) {
        const cJSON *id = cJSON_GetObjectItem(c, "id"), *nm = cJSON_GetObjectItem(c, "name");
        if (!cJSON_IsString(id)) continue;
        char name[100];
        html_escape(cJSON_IsString(nm) ? nm->valuestring : "", name, sizeof(name));
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/voip_circle\" style=\"margin:.4em 0 0\">"
            "<input type=\"hidden\" name=\"circle\" value=\"%s\">"
            "<b>%s</b> "
            "<button type=\"submit\" name=\"action\" value=\"invite\" "
            "title=\"Get a one-time code to send to someone you want in this circle\">Invite</button> "
            "<button type=\"submit\" name=\"action\" value=\"leave\" "
            "title=\"Leave this circle: you and its members can no longer call each other\">Leave</button>"
            "</form>", id->valuestring, name);
        off = append_circle_members(buf, cap, off, cJSON_GetObjectItem(c, "m"));
        off = append_circle_me_form(buf, cap, off, id->valuestring, cJSON_GetObjectItem(c, "m"));
    }
    cJSON_Delete(j);
    return appendf(buf, cap, off, "</div></div>");
}

/* Automatic setup: claim a number from an Analog Redial VoIP provisioner
 * (server/voip-provisioner/) instead of filling in SIP details by hand. */
static int append_voip_prov_section(char *buf, size_t cap, int off)
{
    char url_esc[200];
    html_escape(voip_prov_url(), url_esc, sizeof(url_esc));
    off = appendf(buf, cap, off,
        "<h3>Automatic setup</h3>"
        "<div class=\"twocols\"><div>"
        "<p class=\"hint\">If your SIP server runs the Analog Redial provisioner, enter its "
        "address and your enrollment key once, then pick a number for each line and press "
        "Register. It creates the account and fills in the manual settings below for you.</p>");
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/voip_prov_config\" class=\"settings-form\">"
        "<label title=\"Where the provisioner runs: http:// for your own network, https:// for "
        "one on the internet. Find on network fills this in if the server advertises itself.\">"
        "Provisioner address <input name=\"url\" value=\"%s\" "
        "placeholder=\"http://pbx.local:8077\"></label>"
        "<label title=\"The key the server's administrator gave you, in the form name.secret. "
        "It's never sent over the network and can't be read back from this page.\">"
        "Enrollment key <input type=\"password\" name=\"key\" autocomplete=\"off\" "
        "placeholder=\"%s\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button>"
        "<button type=\"submit\" formaction=\"/voip_prov_find\">Find on network</button></div>"
        "</form>",
        url_esc, voip_prov_has_key() ? "saved — leave blank to keep" : "name.secret");
    if (s_prov_cfg_msg[0]) {
        off = append_prov_result(buf, cap, off, "provcfg", s_prov_cfg_ok, s_prov_cfg_msg);
    } else if (voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled())) {
        off = appendf(buf, cap, off,
            "<p class=\"hint\" id=\"provcfg\">Not tested yet. Press Save to check the connection.</p>");
    }
    off = appendf(buf, cap, off, "</div><div>");

    bool circles = false;
    if (voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled())) {
        int lo = 0, hi = 0;
        bool have_range = voip_prov_number_range(&lo, &hi);
        char range[80] = "";
        if (have_range) snprintf(range, sizeof(range), "Numbers you can register: <b>%d to %d</b>. ", lo, hi);
        off = appendf(buf, cap, off,
            "<p class=\"hint\">%sOther phones on the server dial a line's number directly; another "
            "Analog Redial board dials its SIP prefix first (here <b>%s</b>: %s + 1005).</p>", range,
            dialplan_sip_prefix(), dialplan_sip_prefix());

        int lines = board_hw_config_get().num_lines > 1 ? 2 : 1;
        for (int line = 0; line < lines; line++) {
            const char *cur = voip_user(line);
            bool has_num = all_digits(cur);
            char now[96];
            if (has_num) snprintf(now, sizeof(now), "Now %s (%s)", cur,
                                  voip_is_registered(line) ? "registered" : "not registered yet");
            else snprintf(now, sizeof(now), "No number yet");
            char ph[24];
            snprintf(ph, sizeof(ph), "e.g. %d", have_range ? lo + 5 : 1005);
            char elabel[VOIP_PROV_LABEL_LEN * 6];
            html_escape(voip_prov_line_label(line), elabel, sizeof(elabel));
            off = appendf(buf, cap, off,
                "<form method=\"POST\" action=\"/voip_prov_line\" class=\"settings-form\">"
                "<input type=\"hidden\" name=\"line\" value=\"%d\">"
                "<label title=\"" VOIP_NUMBER_TIP "\">Line %d number <span class=\"hint\">%s</span>"
                "<input name=\"number\" value=\"%s\" placeholder=\"%s\" inputmode=\"numeric\" "
                "pattern=\"[1-9][0-9]{1,9}\" required></label>"
                "<label title=\"Who or what this line is, e.g. Max or Kitchen. Your household and "
                "circles see it next to the number, and it's the caller ID when this line calls "
                "another board. Separate from the board's own name.\">Line %d name "
                "<input name=\"label\" value=\"%s\" maxlength=\"24\" placeholder=\"e.g. Max\"></label>"
                "<div class=\"toolbar sub\">"
                "<button type=\"submit\" name=\"action\" value=\"check\" "
                "title=\"Ask the server whether this number is free\">Check</button>"
                "<button type=\"submit\" name=\"action\" value=\"register\" class=\"primary\" "
                "title=\"Claim this number for this line and restart to connect with it\">Register</button>"
                "<button type=\"submit\" name=\"action\" value=\"label\" formnovalidate "
                "title=\"Save the line's name (no restart)\">Save name</button>%s"
                "</div>",
                line, line + 1, now,
                s_prov_line_override[line] ? s_prov_line_num[line]
                    : (has_num ? cur : (strlen(homecall_number(line)) == 4 ? homecall_number(line) : "")), ph,
                line + 1, elabel,
                (voip_prov_enrolled() && has_num)
                    ? "<button type=\"submit\" name=\"action\" value=\"release\" formnovalidate "
                      "title=\"Give this number back to the server and clear the line\">Release</button>" : "");
            if (s_prov_line_msg[line][0]) {
                char rid[16];
                snprintf(rid, sizeof(rid), "provline%d", line);
                off = append_prov_result(buf, cap, off, rid, s_prov_line_ok[line], s_prov_line_msg[line]);
            } else if (has_num && !voip_prov_enrolled()) {
                /* Works with the SIP server, but this board never registered the number with the
                 * provisioner (typed in by hand, or copied from the board it replaced). */
                off = appendf(buf, cap, off,
                    "<div class=\"statusrow\" style=\"justify-content:flex-start;gap:.6em\">"
                    "<span class=\"pill amber\">!</span><span>%s works with the SIP server, but this board "
                    "hasn't registered it with the provisioner, so Circles and Release aren't available. "
                    "Press <b>Register</b> to keep it. If the server says it's taken, it still belongs to "
                    "another board (one this replaced?): remove that board on the provisioner's admin "
                    "page first.</span></div>", cur);
            }
            off = appendf(buf, cap, off, "</form>");
        }
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Register restarts the board so it connects with the new number.</p>");
        circles = voip_prov_enrolled();
    } else {
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Once the address and key are saved, each line's number is picked here.</p>");
    }
    off = appendf(buf, cap, off, "</div></div>");
    if (circles) off = append_circles_section(buf, cap, off);
    off = appendf(buf, cap, off,
        "<hr class=\"sep\"><h3>Set it up by hand</h3>");
    return off;
}


/* ---- Home-network calls (homecall.h) ---- */
static bool form_field(const char *body, const char *key, char *out, size_t out_len);
static char s_home_msg[2][VOIP_PROV_MSG_LEN];
static bool s_home_ok[2];

/* The other boards homecall has found, one row per numbered line, for the
 * Status page and the Voice over IP tab. */
static int append_home_peers_table(char *buf, size_t cap, int off)
{
    homecall_peer_t peers[HOMECALL_PEERS_MAX];
    size_t n = homecall_peers(peers, HOMECALL_PEERS_MAX);
    if (n == 0) {
        off = appendf(buf, cap, off,
            "<p class=\"hint\">None yet. Other Analog Redial phones on this network show up here; "
            "phones look for each other every minute.</p>");
    } else {
        off = appendf(buf, cap, off, "<table><tr><th>Phone</th><th>Number</th><th>Address</th><th></th></tr>");
        for (size_t i = 0; i < n; i++) {
            if (!peers[i].number[0][0] && !peers[i].number[1][0]) {
                char ename[32 * 6];
                html_escape(peers[i].name, ename, sizeof(ename));
                off = appendf(buf, cap, off,
                    "<tr><td>%s</td><td><span class=\"pill off\">not set up</span></td>"
                    "<td><a href=\"http://%s/\">%s</a></td><td>%s</td></tr>",
                    ename, peers[i].ip, peers[i].ip,
                    "<span class=\"hint\">Online, but no number yet. Give one of its lines a number on its "
                    "Voice over IP tab.</span>");
                continue;
            }
            for (int l = 0; l < 2; l++) {
                const char *num = peers[i].number[l];
                if (!num[0]) continue;
                const char *note = "";
                char prob_note[192];
                if (!strcmp(num, homecall_number(0)) || !strcmp(num, homecall_number(1))) {
                    note = "<span class=\"pill off\">same number as this board</span>";
                } else if (dialplan_home_number_problem(num)) {
                    snprintf(prob_note, sizeof(prob_note),
                             "<span class=\"pill off\">can't be dialled from here: %s</span>",
                             dialplan_home_number_problem(num));
                    note = prob_note;
                }
                char ename[32 * 6];
                html_escape(peers[i].name, ename, sizeof(ename));
                bool two = peers[i].number[0][0] && peers[i].number[1][0];   /* a two-line board: label both */
                off = appendf(buf, cap, off,
                    "<tr><td>%s%s</td><td><code>%s</code></td><td><a href=\"http://%s/\">%s</a></td><td>%s</td></tr>",
                    ename, l ? " (line 2)" : (two ? " (line 1)" : ""), num, peers[i].ip, peers[i].ip, note);
            }
        }
        off = appendf(buf, cap, off, "</table>");
    }
    return off;
}

static int append_home_calls_card(char *buf, size_t cap, int off)
{
    int lines = board_hw_config_get().num_lines > 1 ? 2 : 1;
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Board-to-board calls (local VoIP)</h2>"
        "<div class=\"twocols\"><div>"
        "<p class=\"hint\">Analog Redial boards on the same Wi-Fi network call each other "
        "directly, with no server and no internet: dial the other line's number." HINT_FOLD
        "Each line picks a free 4-digit number the first time the board joins your network; change "
        "it below if you like. On a VoIP server the same 4 digits are the line's default extension, "
        "dialled after the SIP prefix (555 unless changed).<br><br>"
        "Two phones in one room are simplest on <b>one two-line board</b>, where they call each "
        "other with 3-2-1. Phones in different rooms get <b>one board each</b>, numbered here.<br><br>"
        "A <b>VoIP server</b> (below) is different: it reaches any phone registered with it, at home "
        "or away, but you have to run one." HINT_FOLD_END "</p>");
    for (int l = 0; l < lines; l++) {
        const char *num = homecall_number(l);
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/home_number\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<label>Line %d number <span class=\"hint\">%s</span>"
            "<input name=\"number\" value=\"%s\" placeholder=\"e.g. 1234\" inputmode=\"numeric\" "
            "pattern=\"[0-9 -]{0,14}\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>",
            l, l + 1, num[0] ? (homecall_number_is_automatic() ? "picked by this board; other phones dial this"
                                                                : "other phones dial this")
                             : "none: this line can't be called from other phones",
            num);
        if (s_home_msg[l][0]) {
            char rid[16];
            snprintf(rid, sizeof(rid), "homeline%d", l);
            off = append_prov_result(buf, cap, off, rid, s_home_ok[l], s_home_msg[l]);
        }
        off = appendf(buf, cap, off, "</form>");
    }

    off = appendf(buf, cap, off, "</div><div><h3 id=\"homepeers\" style=\"margin-top:0\">"
                                 "Phones found on this network</h3>");
    off = append_home_peers_table(buf, cap, off);
    return appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/home_refresh\" class=\"settings-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\">Look again now</button></div>"
        "</form></div></div></div>");
}

/* POST /home_number -- line=N&number=... ("" clears). */
static esp_err_t home_number_handler(httpd_req_t *req)
{
    char body[128], line_s[4] = {0}, number[24] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "number", number, sizeof(number));
    int line = atoi(line_s) ? 1 : 0;
    s_home_ok[line] = homecall_set_number(line, number, s_home_msg[line], sizeof(s_home_msg[line])) == ESP_OK;
    activity_log("Board-to-board calls: %s", s_home_msg[line]);
    char loc[48];
    snprintf(loc, sizeof(loc), "/settings?tab=voip#homeline%d", line);
    return redirect_to(req, loc);
}

/* POST /home_refresh -- look for other phones now. */
static esp_err_t home_refresh_handler(httpd_req_t *req)
{
    homecall_refresh();
    g_webui_progress++;
    return redirect_to(req, "/settings?tab=voip#homepeers");
}

/* ---- local call targets (localcall.h): a dial code that calls an address on this network ---- */
static char s_lc_msg[140];
static bool s_lc_ok;

static int append_local_targets_card(char *buf, size_t cap, int off)
{
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2 id=\"localcall\">Dial codes for a SIP server on your network</h2>"
        "<p class=\"hint\">Each row gives a <b>dial code</b> to one <b>extension on a SIP server</b> in your own "
        "house, such as an AI voice assistant: dial the code and the board calls it directly. See "
        "<a href=\"https://github.com/InaccurateLabs/Analog-Redial/blob/main/docs/ai-phone.md\" "
        "target=\"_blank\" rel=\"noopener\">the AI phone guide</a>." HINT_FOLD
        "No VoIP account is needed and nothing leaves your network. Example: a server at 192.168.1.20 "
        "answers extension 4000 with an assistant; give it the dial code 275, and dialing 275 talks to it. "
        "The dial or keypad keeps working during the call.<br><br>"
        "Address: the server's IP address or name (server.local). Port: empty means 5060. Dial code: must "
        "not start with 9 or 555. The line needs a board-to-board number above (boards pick one themselves)."
        HINT_FOLD_END "</p>"
        "<form method=\"POST\" action=\"/localcall_set\" class=\"settings-form\">"
        "<table><tr><th>Name</th><th>SIP server address</th><th>Port</th><th>SIP extension</th><th>Dial code</th></tr>");
    for (int i = 0; i < LOCALCALL_MAX; i++) {
        localcall_target_t t = {0};
        localcall_get(i, &t);
        char n[20 * 6], h[40 * 6], u[16 * 6], c[12 * 6];
        html_escape(t.name, n, sizeof(n));
        html_escape(t.host, h, sizeof(h));
        html_escape(t.user, u, sizeof(u));
        html_escape(t.code, c, sizeof(c));
        char port[8] = "";
        if (t.port && t.port != LOCALCALL_PORT_DEFAULT) snprintf(port, sizeof(port), "%u", (unsigned)t.port);
        off = appendf(buf, cap, off,
            "<tr><td><input name=\"n%d\" value=\"%s\" maxlength=\"19\" size=\"12\" placeholder=\"Assistant\"></td>"
            "<td><input name=\"h%d\" value=\"%s\" maxlength=\"39\" size=\"14\" placeholder=\"192.168.1.20\"></td>"
            "<td><input name=\"p%d\" value=\"%s\" maxlength=\"5\" size=\"5\" inputmode=\"numeric\" placeholder=\"5060\"></td>"
            "<td><input name=\"u%d\" value=\"%s\" maxlength=\"15\" size=\"8\" placeholder=\"4000\"></td>"
            "<td><input name=\"c%d\" value=\"%s\" maxlength=\"10\" size=\"8\" inputmode=\"numeric\" placeholder=\"275\"></td></tr>",
            i, n, i, h, i, port, i, u, i, c);
    }
    off = appendf(buf, cap, off,
        "</table><div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>");
    if (s_lc_msg[0]) off = append_prov_result(buf, cap, off, "localcallres", s_lc_ok, s_lc_msg);
    return appendf(buf, cap, off, "</form></div>");
}

static void trim_in_place(char *s)
{
    char *a = s;
    while (*a == ' ') a++;
    size_t n = strlen(a);
    while (n && a[n - 1] == ' ') a[--n] = 0;
    if (a != s) memmove(s, a, n + 1);
}

/* POST /localcall_set -- n0..n3 name, h0.. address, p0.. port, u0.. extension, c0.. dial code. */
static esp_err_t localcall_set_handler(httpd_req_t *req)
{
    char body[1024];
    READ_FORM_OR_RETURN(req, body);
    localcall_target_t t[LOCALCALL_MAX];
    memset(t, 0, sizeof(t));
    s_lc_msg[0] = 0;
    for (int i = 0; i < LOCALCALL_MAX; i++) {
        char key[4], port[8] = {0};
        snprintf(key, sizeof(key), "n%d", i); form_field(body, key, t[i].name, sizeof(t[i].name));
        snprintf(key, sizeof(key), "h%d", i); form_field(body, key, t[i].host, sizeof(t[i].host));
        snprintf(key, sizeof(key), "p%d", i); form_field(body, key, port, sizeof(port));
        snprintf(key, sizeof(key), "u%d", i); form_field(body, key, t[i].user, sizeof(t[i].user));
        snprintf(key, sizeof(key), "c%d", i); form_field(body, key, t[i].code, sizeof(t[i].code));
        trim_in_place(t[i].name); trim_in_place(t[i].host); trim_in_place(port);
        trim_in_place(t[i].user); trim_in_place(t[i].code);
        long pv = atol(port);
        if (port[0] && (pv < 1 || pv > 65535 || strspn(port, "0123456789") != strlen(port))) {
            snprintf(s_lc_msg, sizeof(s_lc_msg), "Row %d: the port must be a number from 1 to 65535", i + 1);
            s_lc_ok = false;
            return redirect_to(req, "/settings?tab=voip#localcall");
        }
        t[i].port = (uint16_t)pv;
    }
    s_lc_ok = localcall_set(t, LOCALCALL_MAX, s_lc_msg, sizeof(s_lc_msg)) == ESP_OK;
    activity_log("Local call targets: %s", s_lc_msg);
    return redirect_to(req, "/settings?tab=voip#localcall");
}

/* The last /voip_pt save's result, shown once on the Dialing mode card. */
static char s_pt_msg[256];
static bool s_pt_ok;

/* Dialing: per line, how dialed numbers reach the SIP server (voip.h's
 * voip_pt_get()), plus the board-wide SIP prefix, end-of-number pause
 * (dialplan.h) and fallback. */
static int append_dialing_mode_card(char *buf, size_t cap, int off)
{
    int nl = (board_hw_config_get().num_lines > 1 || voip_user(1)[0]) ? 2 : 1;
    char pfx[24];
    html_escape(dialplan_sip_prefix(), pfx, sizeof(pfx));
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"dialmode\"><h2>Dialing mode</h2>"
        "<p class=\"hint\">How each line's dialed numbers reach the SIP server:</p><ul class=\"hint\">"
        "<li><b>Phone codes first</b> (the default): this phone's dial tone and dial codes; a "
        "number starting with the SIP prefix (<b>%s</b>) goes to the server without it.</li>"
        "<li><b>Server numbers first</b>: this phone's dial tone; every number goes to the "
        "server, sent after the pause or when you dial #. Dial the local codes prefix first for "
        "this phone's codes. Nothing to set up on the server.</li>"
        "<li><b>Server dial tone (DISA)</b>: lifting the handset calls the server's dial tone "
        "extension, and the server collects every digit and places the call (Asterisk "
        "<code>DISA()</code>; the provisioner's <code>--passthrough</code> option sets it up). The "
        "local codes prefix works the same way.</li></ul>"
        "<p class=\"hint\">Changes apply from the next time the handset is lifted.</p>", pfx);
    for (int l = 0; l < nl; l++)
        if (payphone_on_line(l))
            off = appendf(buf, cap, off,
                "<p class=\"warn-text\">Line %d is a payphone, so it uses phone codes first: "
                "the server can't see the coins.</p>", l + 1);
    off = appendf(buf, cap, off, "<form method=\"POST\" action=\"/voip_pt\" class=\"settings-form\">%s",
                  nl > 1 ? "<div class=\"twocols\">" : "");
    for (int l = 0; l < nl; l++) {
        voip_pt_cfg_t c = voip_pt_get(l);
        char st[200];
        html_escape(telephony_pt_status(l), st, sizeof(st));
        off = appendf(buf, cap, off,
            "<div><p><b>Line %d</b></p>"
            "<label title=\"Needs VoIP on and a number for this line, except phone codes first.\">"
            "Dialing <select name=\"mode%d\">"
            "<option value=\"local\"%s>Phone codes first</option>"
            "<option value=\"server\"%s>Server numbers first</option>"
            "<option value=\"disa\"%s>Server dial tone (DISA)</option></select></label>"
            "<label title=\"Server numbers first and DISA: dial this first to use the board's own "
            "dial codes. Up to 7 of 0-9, * and #. Touch-tone phones can use **; a rotary phone needs "
            "digits, and 11 works in North America, where no number starts with 1-1. It must not "
            "start the way a number your server uses does: the board can't check that.\">"
            "Local codes prefix <input name=\"esc%d\" value=\"%s\" maxlength=\"7\" "
            "pattern=\"[0-9*#]{0,7}\" placeholder=\"none\" inputmode=\"tel\"></label>"
            "<label title=\"DISA only: the extension on the server that answers with dial tone. "
            "Letters, digits, - and _, up to 31.\">Dial tone extension "
            "<input name=\"hot%d\" value=\"%s\" maxlength=\"31\" pattern=\"[A-Za-z0-9_\\-]{1,31}\"></label>"
            "<div class=\"statusrow\"><span class=\"label\">Last server result</span>"
            "<span>%s</span></div></div>",
            l + 1, l,
            c.mode == VOIP_DIAL_LOCAL ? " selected" : "", c.mode == VOIP_DIAL_SERVER ? " selected" : "",
            c.mode == VOIP_DIAL_DISA ? " selected" : "",
            l, c.escape, l, c.hotline, st[0] ? st : "&mdash;");
    }
    off = appendf(buf, cap, off, "%s", nl > 1 ? "</div>" : "");
    off = appendf(buf, cap, off,
        "<p><b>All lines</b></p>"
        "<label title=\"Phone codes first: a number starting with this goes to the server. 1 to 7 "
        "of 0-9 and *; it can't share its start with one of this phone's dial codes. One digit: 1 to "
        "5 (0 is the operator; 6 to 9 are kept for the system).\">SIP prefix "
        "<input name=\"sippfx\" value=\"%s\" maxlength=\"7\" pattern=\"[0-9*]{1,7}\" "
        "inputmode=\"tel\" required></label>"
        "<label title=\"How many digits follow the SIP prefix: the call goes as soon as they're "
        "dialed (555 + 1005). 0: any length, sent after the pause or #.\">Digits after the SIP "
        "prefix <input type=\"number\" name=\"sipdig\" value=\"%u\" min=\"0\" max=\"%d\"></label>"
        "<label title=\"How long after the last digit a number counts as finished: it sends a "
        "server number, and decides between a code and a longer one that starts the same way. "
        "Rotary phones need about 3 s or more.\">Pause that ends a number (seconds) "
        "<input type=\"number\" name=\"pause\" value=\"%u\" min=\"%d\" max=\"%d\"></label>"
        "<label title=\"When the server can't be used (line not registered; for DISA also no "
        "answer within 3 s or an error), use this phone's own dial tone and codes, no prefix "
        "needed. Off: play reorder instead (DISA).\"><input type=\"checkbox\" name=\"fallback\" "
        "value=\"1\"%s> Use this phone's codes when the server is unreachable</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>",
        pfx, (unsigned)dialplan_sip_digits(), DIALPLAN_SIP_DIGITS_MAX,
        (unsigned)dialplan_pause_s(), DIALPLAN_PAUSE_MIN_S, DIALPLAN_PAUSE_MAX_S,
        voip_pt_fallback() ? " checked" : "");
    if (s_pt_msg[0]) {
        off = append_prov_result(buf, cap, off, "dialmoderesult", s_pt_ok, s_pt_msg);
        s_pt_msg[0] = '\0';
    }
    return appendf(buf, cap, off, "</form></div>");
}

static int append_voip_tab(char *buf, size_t cap, int off, const char *checked, const char *result,
                            const char *created, const char *createresult)
{
    char name[32];
    board_name_get(name, sizeof(name));

    bool r0 = voip_is_registered(0);
    char srv_esc[64 * 6], srv_text[64 * 6 + 128];
    html_escape(voip_server(), srv_esc, sizeof(srv_esc));
    if (voip_server()[0] && voip_is_enabled() && !voip_server_found()) {
        snprintf(srv_text, sizeof(srv_text), "%s <span class=\"hint\">(%s)</span>", srv_esc,
                 i18n_str("voip.server_not_found",
                          "not found on this network, still looking"));
    } else {
        snprintf(srv_text, sizeof(srv_text), "%s", srv_esc);
    }
    off = append_home_calls_card(buf, cap, off);
    off = append_local_targets_card(buf, cap, off);

    off = append_feature_bar(buf, cap, off, "VoIP server", voip_is_enabled(), "/voip_enable",
        "Calls through your own SIP server (Asterisk): each line becomes an extension there, "
        "reachable from any phone on that server, at home or away. Separate from board-to-board "
        "calls above, which need no server. Turning it on takes effect after a reboot; turning "
        "it off unregisters every line at once and keeps everything below.");

    /* The server settings only matter once VoIP is turned on, so they start
     * folded away until then. */
    off = appendf(buf, cap, off,
        "<details class=\"voip-hide\"%s><summary>%s</summary>",
        voip_is_enabled() ? " open" : "",
        voip_is_enabled() ? "VoIP server settings" : "VoIP server settings (off: turn VoIP on to use them)");
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>",
        i18n_str("voip.status_title", "Registration"),
        i18n_str("voip.sip_server", "SIP server"),
        voip_server()[0] ? srv_text : i18n_str("voip.not_set", "(not set)"),
        i18n_str("voip.line1", "Line 1"),
        r0 ? "on" : "off", r0 ? i18n_str("voip.registered", "registered") : i18n_str("voip.not_registered", "not registered"));
    /* Shown for a genuine 2-line board, but also whenever a line-2 account
     * is still configured on a 1-line board -- e.g. a board reconfigured
     * down from 2 lines to 1, or a stale account from before -- so there's
     * still a status pill (and, below, form fields) to clear it by. */
    if (board_hw_config_get().num_lines > 1 || voip_user(1)[0]) {
        bool r1 = voip_is_registered(1);
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span class=\"pill %s\">%s</span></div>",
            i18n_str("voip.line2", "Line 2"),
            r1 ? "on" : "off", r1 ? i18n_str("voip.registered", "registered") : i18n_str("voip.not_registered", "not registered"));
    }
    off = appendf(buf, cap, off, "</div>");

    if (voip_is_enabled()) off = append_dialing_mode_card(buf, cap, off);

    /* The on/off switch is the bar at the top of the tab; the settings below
     * stay editable either way and persist in NVS. */
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>SIP server</h2>"
        "<p class=\"hint\">%s</p>"
        "<div id=\"voip-extra\"><hr class=\"sep\">",
        "Fill these in whether VoIP is on or not; they're kept when it's off.");

    off = append_voip_prov_section(buf, cap, off);

    /* Manual setup: server + credentials form, the numbered setup steps and
     * both downloads, for anyone not using the provisioner above. */
    off = appendf(buf, cap, off,
        "<p class=\"hint\">Hover over a field for what goes in it. Each line's number is its "
        "extension on the SIP server and also its SIP username; the password is the one set "
        "for that extension on the server.</p>"
        "<form method=\"POST\" action=\"/voip_set\" class=\"settings-form\">"
        "<label title=\"Name or IP address of your Asterisk or other SIP server, e.g. "
        "pbx.local or 192.168.0.10. UDP port 5060; for another port add it, e.g. voip.example.com:5160.\">"
        "SIP server (name or IP) <input name=\"server\" id=\"voip_server_input\" "
        "oninput=\"voipSyncCheckServer()\" value=\"%s\"></label>",
        voip_server());
    /* Line 2 also shows when an account is left over on a 1-line board, so
     * there's a field to clear it with. */
    int manual_lines = (board_hw_config_get().num_lines > 1 || voip_user(1)[0]) ? 2 : 1;
    for (int line = 0; line < manual_lines; line++) {
        const char *u = voip_user(line);
        off = appendf(buf, cap, off,
            "<label title=\"" VOIP_NUMBER_TIP "\">Line %d number (extension) "
            "<input name=\"user%d\" value=\"%s\" placeholder=\"%s\" inputmode=\"numeric\"></label>%s"
            "<label title=\"The SIP password for this extension, exactly as set on the server. "
            "Leave blank to keep the saved one.\">Line %d password "
            "<input type=\"password\" name=\"pass%d\" placeholder=\"leave blank to keep\"></label>",
            line + 1, line, u,
            strlen(homecall_number(line)) == 4 ? homecall_number(line) : "e.g. 1005",
            (u[0] && !all_digits(u))
                ? "<p class=\"hint\">Not a number other phones can dial — use digits only.</p>" : "",
            line + 1, line);
    }
    off = appendf(buf, cap, off,
        "<div class=\"toolbar sub\">"
        "<button type=\"submit\" class=\"primary\">Save</button>"
        "<a class=\"button\" href=\"/voip_server_script\" download=\"rotary-voip-server-setup.sh\">"
        "Download setup script</a>"
        "<a class=\"button\" href=\"/voip_instructions.txt\" download=\"voip_setup_instructions.txt\">"
        "Download setup instructions</a>"
        "</div></form>");

    char steps[VOIP_INSTR_STEPS][VOIP_INSTR_STEP_LEN];
    build_voip_instructions(steps);
    off = appendf(buf, cap, off,
        "<p class=\"hint\">Setup steps (same wording as the downloadable copy above):</p><ol>");
    for (int i = 0; i < VOIP_INSTR_STEPS && (size_t)off < cap; i++) {
        off = appendf(buf, cap, off, "<li>%s</li>", steps[i]);
    }
    /* Same condition as the Line 2 form field above: a genuine 2-line board,
     * or a stale line-2 account still configured on a 1-line board. Doesn't
     * itself require voip_user(1) to be non-empty -- when it's empty, the
     * block below fills in placeholder digits rather than being skipped, so
     * the example still shows what a 2-line board's second block looks
     * like. */
    bool have_line1 = board_hw_config_get().num_lines > 1 || voip_user(1)[0];
    /* Falls back to placeholder digits if nothing's saved yet, rather than
     * rendering a broken example with an empty [] section name -- but the
     * whole point of this block is to need zero substitution once a real
     * extension IS saved, so say so either way. */
    bool using_placeholders = !voip_user(0)[0];
    off = appendf(buf, cap, off,
        "</ol>"
        "<p class=\"hint\">Prefer to add the line by hand instead of the downloadable script? "
        "Pick whichever matches your server — both end up at the same config, just a different "
        "path to it.</p>"
        "<details><summary>Asterisk (plain — edit config files directly)</summary><ol>"
        "<li>Pick a free extension: use \"Check a number\" below.</li>"
        "<li>SSH into the Asterisk server.</li>"
        "<li>Add an AOR + auth + endpoint trio to <code>/etc/asterisk/pjsip.conf</code> for this "
        "extension number — or just download the setup script above and read it, it's a plain "
        "bash script that writes exactly this. %s Includes a <code>callerid</code> line so "
        "<code>pjsip show endpoints</code>/<code>show contacts</code> shows which board this is, "
        "rather than a bare interchangeable number (the extension itself stays plain digits "
        "either way — that's the part a rotary/DTMF phone actually has to dial), and "
        "<code>rewrite_contact</code>/<code>rtp_symmetric</code> so this still works if the board "
        "ends up at a different site than the server (see \"Setting this up remotely?\" below):</li>"
        "</ol>",
        using_placeholders
            ? "No extension saved yet on this board, so this is a placeholder example (extension "
              "1234/1235) — set and Save a real one in the fields above first, then reload this "
              "page for a paste-ready block using it, no substitution needed."
            : "Using this board's own currently-saved settings, so there's nothing left to "
              "substitute — if you just changed the fields above, Save first and reload this "
              "page so this block picks up the new values.");

    /* Copy-paste example for the manual path, built from this board's
     * actual saved settings when there are any (else the placeholder
     * digits above) -- either way nothing generic to mentally substitute,
     * matching what "just copy and paste into the file" actually needs.
     * Escaped: this text lands inside <pre><code>, a text-node context
     * where an unescaped '<'/'&' in a board name or password isn't just
     * cosmetically wrong the way it is in a form field's value=""
     * attribute elsewhere on this page -- unlike those, this could break
     * the block's own markup or, with '<', inject something that isn't
     * inert here. */
    {
        const char *ext0 = voip_user(0)[0] ? voip_user(0) : "1234";
        const char *rawpass0 = voip_user(0)[0] ? voip_pass(0) : "your-line1-password";
        char ename[192], euser0[192], epass0[288];
        html_escape(name, ename, sizeof(ename));
        html_escape(ext0, euser0, sizeof(euser0));
        html_escape(rawpass0, epass0, sizeof(epass0));
        off = appendf(buf, cap, off,
            "<pre><code>[%s]\n"
            "type=aor\n"
            "max_contacts=1\n"
            "remove_existing=yes\n"
            "\n"
            "[%s]\n"
            "type=auth\n"
            "auth_type=userpass\n"
            "username=%s\n"
            "password=%s\n"
            "\n"
            "[%s]\n"
            "type=endpoint\n"
            "context=rotary\n"
            "disallow=all\n"
            "allow=ulaw,alaw,opus\n"
            "auth=%s\n"
            "aors=%s\n"
            "transport=transport-udp\n"
            "identify_by=username\n"
            "rewrite_contact=yes\n"
            "rtp_symmetric=yes\n"
            "callerid=\"%s Line 1\" &lt;%s&gt;\n",
            euser0, euser0, euser0, epass0, euser0, euser0, euser0, ename, euser0);
        if (have_line1) {
            const char *ext1 = voip_user(1)[0] ? voip_user(1) : "1235";
            const char *rawpass1 = voip_user(1)[0] ? voip_pass(1) : "your-line2-password";
            char euser1[192], epass1[288];
            html_escape(ext1, euser1, sizeof(euser1));
            html_escape(rawpass1, epass1, sizeof(epass1));
            off = appendf(buf, cap, off,
                "\n[%s]\n"
                "type=aor\n"
                "max_contacts=1\n"
                "remove_existing=yes\n"
                "\n"
                "[%s]\n"
                "type=auth\n"
                "auth_type=userpass\n"
                "username=%s\n"
                "password=%s\n"
                "\n"
                "[%s]\n"
                "type=endpoint\n"
                "context=rotary\n"
                "disallow=all\n"
                "allow=ulaw,alaw,opus\n"
                "auth=%s\n"
                "aors=%s\n"
                "transport=transport-udp\n"
                "identify_by=username\n"
                "rewrite_contact=yes\n"
                "rtp_symmetric=yes\n"
                "callerid=\"%s Line 2\" &lt;%s&gt;\n",
                euser1, euser1, euser1, epass1, euser1, euser1, euser1, ename, euser1);
        }
        off = appendf(buf, cap, off, "</code></pre>");
    }

    off = appendf(buf, cap, off,
        "<ol start=\"4\">"
        "<li>Add a matching <code>exten =&gt; &lt;number&gt;,1,Dial(PJSIP/&lt;number&gt;,20)</code> "
        "/ <code>same =&gt; n,Hangup()</code> entry to a <code>[rotary]</code> context in "
        "<code>extensions.conf</code> (create the context if it doesn't exist yet) — again, "
        "using this board's actual extension(s):</li>"
        "</ol>");
    {
        const char *ext0 = voip_user(0)[0] ? voip_user(0) : "1234";
        char euser0[192];
        html_escape(ext0, euser0, sizeof(euser0));
        off = appendf(buf, cap, off,
            "<pre><code>[rotary]\n"
            "exten =&gt; %s,1,Dial(PJSIP/%s,30)\n"
            " same =&gt; n,Hangup()\n",
            euser0, euser0);
        if (have_line1) {
            const char *ext1 = voip_user(1)[0] ? voip_user(1) : "1235";
            char euser1[192];
            html_escape(ext1, euser1, sizeof(euser1));
            off = appendf(buf, cap, off,
                "exten =&gt; %s,1,Dial(PJSIP/%s,30)\n"
                " same =&gt; n,Hangup()\n",
                euser1, euser1);
        }
        off = appendf(buf, cap, off, "</code></pre>");
    }

    off = appendf(buf, cap, off,
        "<ol start=\"5\">"
        "<li><code>asterisk -rx \"pjsip reload\"</code> and "
        "<code>asterisk -rx \"dialplan reload\"</code>.</li>"
        "<li>Back here: same server/extension/password into the Line fields above, Save, reboot "
        "the phone, confirm \"registered\" above.</li>"
        "</ol></details>"

        "<details><summary>FreePBX (GUI)</summary>"
        "<p class=\"hint\">FreePBX manages its own copy of <code>pjsip.conf</code>/"
        "<code>extensions.conf</code> from its database and can overwrite hand edits on "
        "\"Apply Config\" — use its GUI for this instead of the Asterisk steps above, don't mix "
        "the two for the same extension. Menu names/tabs shift a little between versions; look "
        "for these fields if something's not exactly where described.</p><ol>"
        "<li><b>Applications &rarr; Extensions &rarr; + Add Extension &rarr; Add New PJSIP "
        "Extension</b>.</li>"
        "<li><b>User Extension</b>: the plain-digit extension number (same one you'd put in the "
        "Line fields above — \"Check a number\" below first).</li>"
        "<li><b>Display Name</b>: something that identifies this board, e.g. \"%s Line 1\" — "
        "same purpose as the <code>callerid</code> line in the Asterisk path: so this extension "
        "doesn't look like an anonymous number if you're running more than one of these boards.</li>"
        "<li><b>Secret</b> (General tab): the line's password.</li>"
        "<li>If this board is at a different site than the FreePBX server: on the extension's "
        "<b>Advanced</b> tab, look for a NAT-related setting (varies by version — \"NAT Mode\", "
        "sometimes just implied by <code>rewrite_contact</code>/<code>rtp_symmetric</code> "
        "already being on by default) and confirm it's enabled. Same reasoning as the Asterisk "
        "path's note on this — see \"Setting this up remotely?\" below.</li>"
        "<li>Repeat for line 2 if this is a 2-line board.</li>"
        "<li>Click <b>Submit</b>, then the orange <b>Apply Config</b> bar at the top.</li>"
        "<li>Back here: same server/extension/password into the Line fields above, Save, reboot "
        "the phone, confirm \"registered\" above.</li>"
        "</ol></details>"

        "<details><summary>Setting this up remotely (board and server on different networks)?"
        "</summary>"
        "<p class=\"hint\">Both sides need their firewall/router configured, or registration "
        "and/or audio will fail even though everything above is correct:</p>"
        "<ul>"
        "<li><b>This board's side:</b> forward UDP <code>5060</code> (SIP) and UDP "
        "<code>4000-4002</code> (RTP — line 1 uses 4000, line 2 uses 4002) from your router's "
        "WAN interface to this board's LAN IP.</li>"
        "<li><b>The server's side</b> (only if the Asterisk/FreePBX box is <em>also</em> behind a "
        "home-style router, not a cloud/VPS box with its own public IP): forward UDP "
        "<code>5060</code> plus its configured RTP range — Asterisk's default is UDP "
        "<code>10000-20000</code> (<code>rtp.conf</code>; FreePBX: Settings &rarr; Asterisk SIP "
        "Settings &rarr; RTP tab), though many installs narrow that range down.</li>"
        "</ul>"
        "<p class=\"hint\">Port forwarding alone isn't quite enough, though: this board has no "
        "STUN/ICE, so it advertises its own <em>private</em> LAN IP in its SIP/SDP messages — "
        "useless to a server on another network for sending audio back. "
        "<code>rewrite_contact=yes</code>/<code>rtp_symmetric=yes</code> (Asterisk) or the "
        "equivalent NAT setting (FreePBX) tells the server to ignore that and learn this board's "
        "real address from where its packets actually arrive from instead — already included in "
        "the setup script and the copy-paste blocks above, just something to also set if "
        "configuring by GUI. This is the standard way any NAT'd device without STUN registers "
        "with a remote PBX, and works fine through an ordinary home router; a particularly strict "
        "\"symmetric NAT\" or carrier-grade NAT on either end can still defeat it, in which case a "
        "VPN (e.g. WireGuard/Tailscale) between the two sites is the more reliable fix.</p>"
        "<p class=\"hint\">Also worth knowing: this project's SIP/RTP has no TLS/SRTP, so a call "
        "placed over the open internet this way isn't encrypted end to end — fine on a trusted "
        "network, worth keeping in mind on one you don't fully trust.</p>"
        "</details>"
        "</div>",
        name);

    /* 2. Check-before-you-commit: own number field, not tied to the Save
     * form's fields for user0/pass0/etc -- so you can try a few candidates
     * without touching your actual saved line config. Server-rendered
     * redirect-with-result, same no-JS pattern as the rest of this page.
     *
     * The server IS shared with the Save form above, deliberately -- but as
     * a hidden field kept in sync via voipSyncCheckServer() (called on
     * every keystroke in the Save form's server input, and once on load),
     * not the saved voip_server() value. Used to be the latter, which meant
     * typing a new server here to try before committing to it required
     * saving first just to check it -- exactly backwards for a "try before
     * you commit" tool. A visible second text field was tried before that
     * and reverted (read as two unrelated server settings with different
     * wording); mirroring the one you're already typing into avoids both
     * problems. voip_check_handler() still falls back to the saved
     * voip_server() if this arrives empty (no-JS). */
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Check a number</h2>"
        "<p class=\"hint\">Asks the server whether a number is free before you use it.</p>"
        "<form method=\"POST\" action=\"/voip_check\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"server\" id=\"voip_check_server\" value=\"%s\">"
        "<label>Number to check <input name=\"number\" placeholder=\"e.g. 1101\" "
        "pattern=\"[0-9]{2,6}\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">Check availability</button></div>"
        "</form>",
        voip_server());
    if (checked && checked[0]) {
        const char *cls = strcmp(result, "free") == 0 ? "on" : "off";
        const char *label = strcmp(result, "free") == 0 ? "nothing answered: looks free" :
                strcmp(result, "taken") == 0 ? "in use, or not confirmable" :
                "couldn't tell (server unreachable)";
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span class=\"pill %s\">%s</span></div>", checked, cls, label);
    }
    off = appendf(buf, cap, off,
        "<p class=\"hint\">Checks <span id=\"voip_check_server_label\">%s</span>, the server in the field "
        "above (no need to save it first). Only \"looks free\" can be trusted." HINT_FOLD
        "It sends a SIP OPTIONS, and only a clean 404 Not Found counts as free. Asterisk often asks "
        "an unknown number for a password (401) just as it would a real one, so \"in use, or not "
        "confirmable\" may not mean the number is taken. To be sure, ask the server itself: "
        "<code>asterisk -rx \"pjsip show endpoint &lt;number&gt;\"</code>." HINT_FOLD_END "</p>"
        "<script>"
        "function voipSyncCheckServer(){"
        "var v=document.getElementById('voip_server_input').value;"
        "document.getElementById('voip_check_server').value=v;"
        "document.getElementById('voip_check_server_label').textContent=v||'(no SIP server saved yet)';"
        "}"
        "voipSyncCheckServer();"
        "</script></div>"
        "</div></details>", /* closes #voip-extra, then the folded-away server settings */
        voip_server()[0] ? voip_server() : "(no SIP server saved yet)");

    return off;
}

/* Bluetooth Classic audio companion (BM64, or a second ESP32 running
 * Bluedroid) -- see archive/BLUETOOTH_AUDIO_UPGRADE.md and bt_companion.h.
 * No hardware exists on any board yet, so the master switch defaults off;
 * this tab exists now so there's a real, working place to flip it on and
 * see honest status once a daughter board is actually wired in, rather
 * than adding the UI at the same time as the hardware. Same master-switch
 * pattern as the VOIP tab above: only the enable checkbox shows when off,
 * everything else collapses into #bt-extra. */
/* "Module configuration" card: a stock BM64 ships routing audio to I2S for
 * the EVB's external DAC, so the analog pin this board taps stays silent
 * until a few EEPROM bytes are changed (Bluetooth/BM64_AUDIO_DEBUG.md has the
 * full derivation). The check is keyed on the module's own BD address rather
 * than a plain "already done" flag, so swapping the BM64 or moving this
 * ESP32 to another board re-prompts instead of trusting a stale marker.
 * Deliberately a button, not something done on every boot: it costs two
 * module resets and ~15s of Bluetooth downtime. */
static int append_bt_config_card(char *buf, size_t cap, int off,
                                 const bt_companion_status_t *st)
{
    bm64_config_report_t rep;
    bool have_report = bt_companion_config_last_report(&rep);
    bool verified    = bt_companion_config_is_verified();

    const char *pill_cls  = verified ? "on" : "warn";
    const char *pill_text = verified
        ? i18n_str("bt.cfg_verified", "verified")
        : (st->bd_addr[0] ? i18n_str("bt.cfg_unverified", "not checked yet")
                          : i18n_str("bt.cfg_unknown", "unknown"));

    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>"
        "<p class=\"hint\">%s</p>",
        i18n_str("bt.cfg_title", "Module configuration"),
        i18n_str("bt.cfg_label", "Audio output settings"),
        pill_cls, pill_text,
        i18n_str("bt.cfg_hint",
                 "A factory BM64 sends audio out over I2S to an external DAC, which this board "
                 "doesn't use — it taps the module's analog output instead, so audio stays "
                 "silent until a few EEPROM bytes are corrected. This checks them and fixes any "
                 "that are wrong. Bluetooth drops for about 15 seconds and a paired phone will "
                 "need to reconnect."));

    if (have_report) {
        off = appendf(buf, cap, off,
            "<table class=\"filetable\"><thead><tr><th>%s</th><th>%s</th><th>%s</th>"
            "<th>%s</th><th>%s</th></tr></thead><tbody>",
            i18n_str("bt.cfg_col_addr", "Address"),
            i18n_str("bt.cfg_col_found", "Found"),
            i18n_str("bt.cfg_col_want", "Wanted"),
            i18n_str("bt.cfg_col_state", "State"),
            i18n_str("bt.cfg_col_what", "What it controls"));
        for (int i = 0; i < rep.n_items && i < BM64_CONFIG_ITEM_MAX; i++) {
            const bm64_config_item_t *it = &rep.items[i];
            const char *state = it->written
                ? i18n_str("bt.cfg_state_written", "fixed")
                : (it->found == it->expected ? i18n_str("bt.cfg_state_ok", "ok")
                                             : i18n_str("bt.cfg_state_bad", "wrong"));
            char what[160];
            html_escape(it->what ? it->what : "", what, sizeof(what));
            off = appendf(buf, cap, off,
                "<tr><td>0x%04X</td><td>%02X</td><td>%02X</td><td>%s</td><td>%s</td></tr>",
                it->addr, it->found, it->expected, state, what);
        }
        off = appendf(buf, cap, off, "</tbody></table>");

        if (rep.error[0]) {
            char esc[128];
            html_escape(rep.error, esc, sizeof(esc));
            off = appendf(buf, cap, off,
                "<p class=\"hint err\">%s</p>", esc);
        } else {
            off = appendf(buf, cap, off,
                "<p class=\"hint\">%s</p>",
                rep.ok ? i18n_str("bt.cfg_all_ok", "All bytes correct.")
                       : i18n_str("bt.cfg_still_wrong", "Some bytes are still wrong."));
        }
    }

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/bt_config_check\" class=\"settings-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\"%s>%s</button></div>"
        "</form>"
        "</div>",
        st->link_up ? "" : " disabled",
        i18n_str("bt.cfg_button", "Check and repair module configuration"));
    return off;
}

/* Feature-bar lead-in while the BT401 sleep timer has the radio off; "" otherwise. */
static const char *st_asleep_html(void)
{
    static char h[200];
    if (!bt_companion_get_status().asleep) return "";
    snprintf(h, sizeof(h), "<b>Asleep:</b> no phone connected for %u h, radio off. Lift a handset or "
             "press Start pairing to wake it.</p><p class=\"hint\">", (unsigned)bt_companion_sleep_hours_get());
    return h;
}

static int append_bluetooth_tab(char *buf, size_t cap, int off)
{
    bool bt_on = bt_companion_enabled();
    board_bt_module_t bt_mod = bt_companion_module();

    /* Which module the board booted with, and what it can't do. The choice
     * itself is the Board hardware card on Hardware, since it needs a reboot. */
    const char *mod_text;
    if (bt_mod == BOARD_BT_BM64) {
        mod_text = i18n_str("bt.module_bm64",
            "<b>BM64</b> module (Microchip). Can ring this phone, answer, hang up, show caller ID "
            "and dial out.");
    } else if (bt_mod == BOARD_BT_BT401) {
        mod_text = i18n_str("bt.module_bt401",
            "<b>BT401</b> module (DFRobot DFR0781). Can ring this phone, answer, hang up, show "
            "caller ID and dial out. No setup step needed.");
    } else {
        mod_text = i18n_str("bt.module_none",
            "None chosen.");
    }
    const char *bt401_features = (bt_mod == BOARD_BT_BT401)
        ? i18n_str("bt.features_bt401_html",
            "<p class=\"hint\">Pair a cell phone or laptop and the rotary phone on line 1 "
            "acts as its handset, like a Bluetooth headset.</p>"
            "<ul>"
            "<li><b>Incoming calls ring the phone.</b> Lift the handset to answer, hang up to "
            "end the call.</li>"
            "<li><b>Caller ID</b> shows in the activity log when the phone sends it.</li>"
            "<li><b>Dial out</b> through the paired phone: dial 9 and then the number. Dial "
            "codes work as usual.</li>"
            "<li><b>Calls placed on the paired phone</b> can be moved to this handset.</li>"
            "</ul>")
        : NULL;

    {
        /* What the boot-time check of the J2 UART found (bt_companion_init). */
        bt_companion_detect_t d = bt_companion_detect_result();
        static const char *const nm[] = { "none", "BM64", "BT401" };
        if (d.ran && d.changed && d.was == BOARD_BT_NONE) {
            off = appendf(buf, cap, off,
                "<div class=\"card wide\"><p>A <b>%s</b> was found on the Bluetooth header "
                "at boot, and the setting is now %s.</p></div>", nm[d.found], nm[d.found]);
        } else if (d.ran && d.changed) {
            off = appendf(buf, cap, off,
                "<div class=\"card wide\"><p class=\"warn-text\">A <b>%s</b> was found on the "
                "Bluetooth header, but the setting said <b>%s</b>, so it was changed to %s. "
                "(With the wrong setting the call audio is quiet.)</p></div>",
                nm[d.found], nm[d.was], nm[d.found]);
        } else if (d.ran && d.found == BOARD_BT_NONE && d.was != BOARD_BT_NONE) {
            off = appendf(buf, cap, off,
                "<div class=\"card wide\"><p class=\"warn-text\">The setting says a <b>%s</b> is "
                "fitted, but nothing answered on the Bluetooth header at boot. Check its "
                "power and wiring.</p></div>", nm[d.was]);
        }
    }

    {
        board_bt_module_t want = board_hw_config_get().bt_module;
        const char *note;
        if (want != bt_mod) {
            note = "The module choice changed in <a href=\"/settings?tab=hardware#hwconfig\">Hardware "
                   "&rarr; Board hardware</a>: reboot to apply it.";
        } else if (bt_mod == BOARD_BT_NONE) {
            note = "Needs a Bluetooth module on the board. Choose the one you fitted in "
                   "<a href=\"/settings?tab=hardware#hwconfig\">Hardware &rarr; Board hardware</a> and "
                   "reboot: that turns Bluetooth on.";
        } else if (bt_mod == BOARD_BT_BT401) {
            static char bt401_note[1600];
            uint8_t sh = bt_companion_sleep_hours_get();
            char sleep_now[96];
            if (sh) snprintf(sleep_now, sizeof(sleep_now), "on, after %u h with no phone", (unsigned)sh);
            else snprintf(sleep_now, sizeof(sleep_now), "off");
            if (!bt_on) {
                snprintf(bt401_note, sizeof(bt401_note), "%s",
                    "The module is in its idle mode with its radio off (about 7 mA). Turn Bluetooth "
                    "on to pair or use a phone; the setting is kept across reboots.");
            } else {
                snprintf(bt401_note, sizeof(bt401_note),
                    "%s"
                    "Off puts the module in its idle mode: its radio stops, no phone can connect "
                    "or ring this phone, and it draws about 7 mA instead of 13-30 mA.</p>"
                    "<p class=\"hint\"><b>Save up to about 1 kWh a year:</b> Bluetooth can sleep after "
                    "some hours with no phone connected (now: %s, in "
                    "<a href=\"/settings?tab=hardware#bt-sleep\">Hardware &rarr; Low-power idle mode</a>).</p>"
                    "<details class=\"hint-detail\"><summary>Pros and cons</summary><ul class=\"hint\">"
                    "<li><b>Pro:</b> a module searching for a phone that isn't there draws about 30 mA "
                    "around the clock; asleep it draws about 7 mA.</li>"
                    "<li><b>Pro:</b> nothing to do to wake it: lift any handset (or a VoIP call comes in, "
                    "or press Start pairing). Pairings are kept, so no re-pairing.</li>"
                    "<li><b>Con:</b> while it sleeps your phone can't reconnect when it comes back in range, "
                    "so its calls don't ring this phone until someone lifts a handset.</li>"
                    "<li><b>Con:</b> after a wake it takes several seconds, plus however long the phone "
                    "takes to reconnect, before 9 dials out.</li>"
                    "<li>A connected phone keeps it awake, so a phone that stays in range is never "
                    "affected.</li></ul></details><p class=\"hint\">",
                    st_asleep_html(), sleep_now);
            }
            note = bt401_note;
        } else if (!bt_on) {
            note = "Paused from the console (<code>bt_enable 0</code>); a reboot turns it back on.";
        } else {
            note = "On because a module is chosen in <a href=\"/settings?tab=hardware#hwconfig\">Hardware "
                   "&rarr; Board hardware</a>. Choose None there to turn it off.";
        }
        off = append_feature_bar(buf, cap, off, "Bluetooth", bt_on && bt_mod != BOARD_BT_NONE,
                                 (want == bt_mod && bt_mod == BOARD_BT_BT401) ? "/bt_enable_set" : NULL,
                                 note);
    }

#if !(CONFIG_BOARD_TYPE_SMD5 || \
      CONFIG_BOARD_TYPE_SMD6 || CONFIG_BOARD_TYPE_SMD7)
    /* Only a V5 board has the Bluetooth header: say so before anything else on the tab. */
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2><p class=\"warn-text\">%s</p></div>",
        i18n_str("bt.needs_v5_title", "Needs a V5 board"),
        i18n_str("bt.needs_v5",
            "Bluetooth needs a <b>V5 (SMD5) board</b> with the BM64 companion board. On a V4 "
            "(SMD4) or older board it means serious hand modification: wiring the BM64 module's "
            "power, both audio directions and its UART to this board, plus a spare GPIO for its "
            "power button."));
#endif
    const char *features_html = bt401_features ? bt401_features : i18n_str("bt.features_html",
            "<p class=\"hint\">Pair a cell phone or laptop and the rotary phone on line 1 "
            "acts as its handset, like a Bluetooth headset.</p>"
            "<ul>"
            "<li><b>Incoming calls ring the phone.</b> Anything that rings through the paired "
            "device's Bluetooth headset rings the bell here: cell calls, and usually FaceTime, "
            "WhatsApp, Zoom and similar apps too. Lift the handset to answer, hang up to end "
            "the call.</li>"
            "<li><b>Caller ID</b> shows in the activity log when the phone sends it.</li>"
            "<li><b>Dial out: 9, then area code + number.</b> Dial 9 like you would for an outside "
            "line on a work phone: the dial tone pulses a few times, then goes back to steady. Dial "
            "the ten digits (e.g. 9, then 415-555-0123) and the call goes out through the paired "
            "phone as soon as the last digit is dialed. The leading 9 keeps real numbers apart from "
            "this phone's own short codes, so 211 still records a message. Dial codes can't start "
            "with 9 for this reason.</li>"
            "<li><b>Everything else keeps working.</b> With a phone connected but no call up, "
            "picking up still gives dial tone and all the usual dial codes.</li>"
            "<li><b>Calls placed on the paired phone</b> can be moved to this handset: pick up "
            "(or already be off-hook) once the call's audio is routed to Bluetooth.</li>"
            "<li><b>Two devices</b> can be connected at once; answer and hang-up go to "
            "whichever one has the call.</li>"
            "</ul>"
            "<p class=\"hint\">Not supported: music playback controls, dialing out on line 2, "
            "and numbers that aren't 1 + 10 digits (7-digit local or international). "
            "Bluetooth audio is always wired to line 1.</p>");

    bt_companion_status_t st = bt_companion_get_status();
    const char *link_pill = st.link_up ? "on" : "off";
    const char *link_text = st.link_up
        ? i18n_str("bt.link_up", "responding")
        : st.asleep ? i18n_str("bt.link_asleep", "asleep (radio off)")
                    : i18n_str("bt.link_down", "not responding");
    const char *bt_pill = st.bt_connected ? "on" : "off";
    const char *bt_conn_text = st.bt_connected ? i18n_str("bt.connected", "connected")
                                                : i18n_str("bt.not_connected", "not connected");
    char paired[BT_COMPANION_NAME_MAX * 6];
    html_escape(st.bt_connected ? st.paired_name : i18n_str("bt.none_paired", "(none)"),
                paired, sizeof(paired));
    /* What to pick in the phone's Bluetooth list. */
    char pair_name_row[360] = "";
    if (bt_companion_module() == BOARD_BT_BT401) {
        char pn[40], pn_h[240];
        bt401_pairing_name(pn, sizeof(pn));
        html_escape(pn, pn_h, sizeof(pn_h));
        snprintf(pair_name_row, sizeof(pair_name_row),
                 "<div class=\"statusrow\"><span class=\"label\">Name to pick when pairing</span>"
                 "<span><b>%s</b></span></div>", pn_h);
    } else if (bt_companion_module() == BOARD_BT_BM64) {
        char pn[40], pn_h[240];
        bt_board_pairing_name(pn, sizeof(pn));
        html_escape(pn, pn_h, sizeof(pn_h));
        snprintf(pair_name_row, sizeof(pair_name_row),
                 "<div class=\"statusrow\"><span class=\"label\">Name to pick when pairing</span>"
                 "<span><b>%s</b></span></div>", pn_h);
    }
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span id=\"bt-link-pill\" class=\"pill %s\">%s</span></div>"
        "<div class=\"statusrow\"%s id=\"bt-addr-row\"><span class=\"label\">%s</span>"
        "<span id=\"bt-addr\">%s</span></div>"
        "%s"
        "<div class=\"statusrow\"%s id=\"bt-paired-row\"><span class=\"label\">%s</span>"
        "<span id=\"bt-paired-pill\" class=\"pill %s\">%s</span></div>"
        "<div class=\"statusrow\"%s id=\"bt-paired-name-row\"><span class=\"label\">%s</span>"
        "<span id=\"bt-paired-name\">%s</span></div>",
        i18n_str("bt.status_title", "Status"),
        i18n_str("bt.link_label", "Companion board"), link_pill, link_text,
        (st.link_up && st.bd_addr[0]) ? "" : " hidden",
        i18n_str("bt.own_addr_label", "This module's Bluetooth address"), st.bd_addr,
        pair_name_row,
        st.link_up ? "" : " hidden",
        i18n_str("bt.paired_phone_label", "Paired phone/laptop"), bt_pill, bt_conn_text,
        st.link_up ? "" : " hidden",
        i18n_str("bt.paired_name_label", "Name"), paired);

    /* Live status: polls the shared /api/status JSON (already carries
     * bt_link_up/bt_connected/bt_paired_name, see build_status_json())
     * instead of a dedicated endpoint. The pairing button gets its own
     * transient "Pairing..." / "Paired!" states so clicking it actually
     * shows something happened -- previously it just re-rendered the same
     * static page on submit, with no feedback while the phone/laptop side
     * hadn't paired yet. */
    char js_link_asleep[48];
    js_escape(i18n_str("bt.link_asleep", "asleep (radio off)"), js_link_asleep, sizeof(js_link_asleep));
    char js_link_up[48], js_link_down[48], js_connected[48], js_not_connected[48],
         js_none_paired[48], js_pair_btn[64], js_pairing[64], js_paired[48];
    js_escape(i18n_str("bt.link_up", "responding"), js_link_up, sizeof(js_link_up));
    js_escape(i18n_str("bt.link_down", "not responding"), js_link_down, sizeof(js_link_down));
    js_escape(i18n_str("bt.connected", "connected"), js_connected, sizeof(js_connected));
    js_escape(i18n_str("bt.not_connected", "not connected"), js_not_connected, sizeof(js_not_connected));
    js_escape(i18n_str("bt.none_paired", "(none)"), js_none_paired, sizeof(js_none_paired));
    js_escape(i18n_str("bt.pair_button", "Start pairing"), js_pair_btn, sizeof(js_pair_btn));
    js_escape(i18n_str("bt.pair_button_pairing", "Pairing... check your phone/laptop"),
              js_pairing, sizeof(js_pairing));
    js_escape(i18n_str("bt.pair_button_paired", "Paired!"), js_paired, sizeof(js_paired));

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/bt_pair\" class=\"settings-form\" id=\"bt-pair-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" id=\"bt-pair-btn\"%s>%s</button></div>"
        "</form>"
        "<p class=\"hint\" id=\"bt-pair-hint\">%s</p>"
        "</div>"
        "<script>(function(){"
        "var I={"
        "linkUp:'%s',linkDown:'%s',linkAsleep:'%s',connected:'%s',notConnected:'%s',nonePaired:'%s',"
        "pairBtn:'%s',pairing:'%s',paired:'%s'"
        "};"
        "var linkPill=document.getElementById('bt-link-pill');"
        "var addrRow=document.getElementById('bt-addr-row');"
        "var addrEl=document.getElementById('bt-addr');"
        "var pairedRow=document.getElementById('bt-paired-row');"
        "var pairedPill=document.getElementById('bt-paired-pill');"
        "var nameRow=document.getElementById('bt-paired-name-row');"
        "var nameEl=document.getElementById('bt-paired-name');"
        "var btn=document.getElementById('bt-pair-btn');"
        "var form=document.getElementById('bt-pair-form');"
        "var pairing=false, pairingTimeout=null, asleep=false;"
        "function setBtnState(state){"
        "btn.classList.remove('is-busy','is-active');"
        "if(state==='pairing'){btn.disabled=true;btn.classList.add('is-busy');btn.textContent=I.pairing;}"
        "else if(state==='paired'){btn.disabled=false;btn.classList.add('is-active');btn.textContent=I.paired;}"
        "else{btn.disabled=(linkPill.className.indexOf('on')<0)&&!asleep;btn.textContent=I.pairBtn;}"
        "}"
        "function poll(){"
        "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
        "var up=!!d.bt_link_up, conn=!!d.bt_connected; asleep=!!d.bt_asleep;"
        "linkPill.className='pill '+(up?'on':'off');linkPill.textContent=up?I.linkUp:(asleep?I.linkAsleep:I.linkDown);"
        "addrRow.hidden=!(up&&d.bt_addr); if(d.bt_addr)addrEl.textContent=d.bt_addr;"
        "pairedRow.hidden=!up; nameRow.hidden=!up;"
        "pairedPill.className='pill '+(conn?'on':'off');pairedPill.textContent=conn?I.connected:I.notConnected;"
        "nameEl.textContent=conn?(d.bt_paired_name||''):I.nonePaired;"
        "if(!up&&!asleep){btn.disabled=true;}"
        "if(pairing&&conn){"
        "pairing=false; if(pairingTimeout)clearTimeout(pairingTimeout);"
        "setBtnState('paired');"
        "setTimeout(function(){if(!pairing)setBtnState('idle');},4000);"
        "} else if(!pairing){"
        "setBtnState('idle');"
        "}"
        "}).catch(function(){});"
        "}"
        "form.addEventListener('submit',function(ev){"
        "ev.preventDefault();"
        "pairing=true; setBtnState('pairing');"
        "fetch('/bt_pair',{method:'POST'}).catch(function(){});"
        "if(pairingTimeout)clearTimeout(pairingTimeout);"
        "pairingTimeout=setTimeout(function(){pairing=false;setBtnState('idle');},45000);"
        "});"
        "setInterval(function(){if(pairing)poll();},3000);"
        "})();</script>",
        (st.link_up || st.asleep) ? "" : " disabled",
        i18n_str("bt.pair_button", "Start pairing"),
        st.link_up
            ? i18n_str("bt.pair_hint", "Puts the companion board into pairing mode — on your "
                                        "phone/laptop, look for it in the Bluetooth device list "
                                        "the same way you'd pair any headset.")
            : i18n_str("bt.pair_hint_down",
                       "Greyed out because the companion board isn't responding yet — check the "
                       "UART wiring (GPIO16/17, crossed TX/RX) once it's connected."),
        js_link_up, js_link_down, js_link_asleep, js_connected, js_not_connected, js_none_paired,
        js_pair_btn, js_pairing, js_paired);

    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2><p class=\"hint\">%s</p>%s</div>",
        i18n_str("bt.module_title", "Module"), mod_text,
        "");
    off = appendf(buf, cap, off, "<div class=\"card wide\"><h2>%s</h2>%s</div>",
        i18n_str("bt.features_title", "What Bluetooth can do"), features_html);

    /* The EEPROM step is a BM64 thing; the BT401 has no equivalent. */
    if (bt_mod != BOARD_BT_BT401) off = append_bt_config_card(buf, cap, off, &st);

    return off;
}

/* The alarm's or the timer's ring pattern, as a small form, with a button
 * that saves and rings it once on line 1. */
static int append_ring_pattern_form(char *buf, size_t cap, int off, board_ring_use_t use)
{
    board_ring_pattern_t p = board_ring_pattern_get(use);
    return appendf(buf, cap, off,
        "<h3>How it rings</h3>"
        "<form method=\"POST\" action=\"/ring_pattern\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"use\" value=\"%s\">"
        "<label>Ring for (seconds) <input type=\"number\" name=\"on\" value=\"%u.%u\" min=\"%u.%u\" max=\"%u\" step=\"0.1\" required></label>"
        "<label>Then pause (seconds) <input type=\"number\" name=\"off\" value=\"%u.%u\" min=\"%u.%u\" max=\"%u\" step=\"0.1\" required></label>"
        "<label>Rings each time <input type=\"number\" name=\"count\" value=\"%u\" min=\"1\" max=\"%d\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">Save</button>"
        "<button type=\"submit\" name=\"test\" value=\"1\">Save &amp; ring line 1</button></div></form>",
        use == BOARD_RING_TIMER ? "timer" : "alarm",
        (unsigned)(p.on_ms / 1000), (unsigned)(p.on_ms % 1000 / 100),
        (unsigned)(BOARD_RING_ON_MIN_MS / 1000), (unsigned)(BOARD_RING_ON_MIN_MS % 1000 / 100),
        (unsigned)(BOARD_RING_ON_MAX_MS / 1000),
        (unsigned)(p.off_ms / 1000), (unsigned)(p.off_ms % 1000 / 100),
        (unsigned)(BOARD_RING_OFF_MIN_MS / 1000), (unsigned)(BOARD_RING_OFF_MIN_MS % 1000 / 100),
        (unsigned)(BOARD_RING_OFF_MAX_MS / 1000),
        (unsigned)p.count, BOARD_RING_COUNT_MAX);
}

/* Alarm (dial 256): what it asks, and what it says when it rings. */
static int append_alarm_tab(char *buf, size_t cap, int off,
                             dialplan_entry_info_t *entries, size_t n)
{
    off = appendf(buf, cap, off, "<div class=\"card wide\" id=\"alarm\"><h2>Alarm</h2><div class=\"threecols\"><div>");
    for (size_t i = 0; i < n; i++) {
        if (strcmp(entries[i].default_code, "256") != 0) continue;
        off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    }
    off = append_hint(buf, cap, off,
        "Dial the alarm code, then the time as four digits on a 24 hour clock: 0730 is 7:30 am, "
        "1815 is 6:15 pm. Dial 9 9 instead to cancel. It rings once, at the next time that "
        "matches; lift the handset to hear the message.",
        "It rings in its own pattern, set below, so it isn't mistaken for a call: three 2 second "
        "rings a second apart unless changed, repeated up to 8 times with a 17 second pause. During quiet hours it stays silent unless the box below is ticked; "
        "lifting the handset still plays the message. The time is the board's own clock, which comes "
        "from the internet through Wi-Fi and uses the time zone set on the General tab. An "
        "alarm is kept through a restart (one that came and went while the board was off for "
        "more than 10 minutes is dropped). Each line has its own. Edit either text and use "
        "\"Save &amp; generate on server\" (with a VoIP provisioner) or <code>gen_prompt.py "
        "--sync</code>; until then the built-in recording plays.");
    for (int l = 0; l < board_hw_config_get().num_lines && l < 2; l++) {
        time_t at = telephony_alarm_get(l);
        if (at <= 0) continue;
        struct tm lt;
        localtime_r(&at, &lt);
        char when[32];
        strftime(when, sizeof(when), "%a %H:%M", &lt);
        off = appendf(buf, cap, off, "<p class=\"hint\"><b>Line %d: alarm set for %s</b></p>", l + 1, when);
    }
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/alarm_quiet\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"on\" value=\"1\"%s> Override quiet hours (alarms ring anyway)</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">Save</button></div></form>",
        board_alarm_quiet_override_get() ? " checked" : "");
    off = append_ring_pattern_form(buf, cap, off, BOARD_RING_ALARM);
    off = appendf(buf, cap, off, "</div><div><h3>The question</h3>");
    off = append_prompt_field_rows(buf, cap, off, ALARM_PROMPT_NAME, ALARM_PROMPT_TEXT, 3);
    off = appendf(buf, cap, off, "</div><div><h3>When the alarm rings</h3>");
    off = append_prompt_field_rows(buf, cap, off, ALARM_DONE_NAME, "This is your alarm.", 3);
    return appendf(buf, cap, off, "</div></div></div>");
}

/* Weather report (dial 1212, weather.h): the place, what it says, and its voice pack. */
static const char WEATHER_JS[] =
    "function wxSearch(){var q=document.getElementById('wxq').value.trim(),r=document.getElementById('wxres');"
    "if(!q)return;r.textContent='Searching...';"
    "fetch('https://geocoding-api.open-meteo.com/v1/search?count=6&language=en&format=json&name='+encodeURIComponent(q))"
    ".then(function(x){return x.json()}).then(function(j){r.textContent='';"
    "if(!j.results||!j.results.length){r.textContent='No place found by that name.';return;}"
    "j.results.forEach(function(p){var n=[p.name,p.admin1,p.country].filter(Boolean).join(', ');"
    "var b=document.createElement('button');b.type='button';b.textContent=n;b.style.display='block';b.style.margin='4px 0';"
    "b.onclick=function(){document.getElementById('wxplace').value=n.slice(0,63);"
    "document.getElementById('wxlat').value=p.latitude;document.getElementById('wxlon').value=p.longitude;"
    "document.getElementById('wxshow').textContent=n+' (save to keep it)';r.textContent='';"
    /* Fahrenheit where it's the everyday unit (US and its territories, Liberia, and a few
     * Caribbean and Pacific countries), Celsius everywhere else; the select can still be changed. */
    "document.getElementById('wxunits').value=/^(US|PR|GU|VI|AS|MP|UM|LR|BS|BZ|KY|PW|FM|MH)$/.test(p.country_code||'')?'f':'c';};r.appendChild(b);});})"
    ".catch(function(){r.textContent='The search runs in this browser: it needs internet access.';});}"
    "function wxPoll(){var ac=new AbortController();setTimeout(function(){ac.abort();},4000);"
    "fetch('/api/weather',{signal:ac.signal,cache:'no-store'}).then(function(x){return x.json()}).then(function(j){"
    "var t='downloading... '+(j.size?Math.round(100*j.done/j.size)+'%':'');"
    "['','2'].forEach(function(k){var e=document.getElementById('wxprog'+k),b=document.getElementById('wxbar'+k),"
    "n=document.getElementById('wxnote'+k);if(e)e.textContent=t;if(n)n.textContent='';"
    "if(b&&j.size)b.value=Math.round(100*j.done/j.size);});"
    "if(j.pack!=2)location.reload();else setTimeout(wxPoll,1500);}).catch(function(){"
    "var p=Math.min(95,Math.round((Date.now()-(window.wxT0=window.wxT0||Date.now()))/400));"
    "['','2'].forEach(function(k){var e=document.getElementById('wxprog'+k),b=document.getElementById('wxbar'+k),"
    "n=document.getElementById('wxnote'+k);if(e)e.textContent='downloading... about '+p+'%';"
    "if(n)n.textContent='Page stopped until the download is done.';if(b)b.value=p;});setTimeout(wxPoll,3000);});}";

static int append_weather_card(char *buf, size_t cap, int off)
{
    weather_pack_recheck();
    weather_cfg_t c = weather_cfg();
    weather_status_t st = weather_status();
    const char *code = "1212";
    dialplan_fixed_info_t fx[32];
    size_t nfx = dialplan_list_fixed(fx, 32);
    for (size_t i = 0; i < nfx; i++)
        if (!strcmp(fx[i].info.default_code, "1212")) code = fx[i].info.code;

    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"weather\"><h2>Weather report</h2><script>%s</script><div class=\"threecols\"><div>",
        WEATHER_JS);
    off = append_guide_row(buf, cap, off, code, "Weather report", c.enabled && st.pack == WEATHER_PACK_READY ? 1 : 2);
    off = append_hint(buf, cap, off,
        "Dial it to hear the forecast for the place set here, read out like the old weather lines: "
        "right now, today and tomorrow.",
        "The forecast is Open-Meteo's (open-meteo.com, free, no account), fetched every 2 to 4 hours while "
        "the report is on; the place is rounded to about 1 km when asking. The voice is a pack of recorded words and numbers (about 1 MB, English; the speaking "
        "clock, dials 6478 and 863, uses it too), downloaded from the project's GitHub; it's kept in internal storage on a 16 MB board and "
        "needs a microSD card on an 8 MB one. Change the code under Built-in codes below.");

    /* The voice pack. */
    char size_kb[24] = "";
    if (st.pack_bytes) snprintf(size_kb, sizeof(size_kb), ", %u KB", (unsigned)((st.pack_bytes + 512) / 1024));
    if (st.pack == WEATHER_PACK_INSTALLING) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Voice pack</span><span id=\"wxprog\">downloading...</span></div>"
            "<progress id=\"wxbar\" max=\"100\" value=\"0\" style=\"width:100%%\"></progress>"
            "<p class=\"hint\" id=\"wxnote\"></p><script>setTimeout(wxPoll,1000);</script>");
    } else {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Voice pack</span><span>%s%s%s</span></div>",
            st.pack == WEATHER_PACK_READY ? "installed" : "not installed", size_kb,
            st.pack == WEATHER_PACK_READY ? (st.pack_on_sd ? ", on the microSD card" : ", internal storage") : "");
        char wlang[8];
        board_language_get(wlang, sizeof(wlang));
        if (st.pack == WEATHER_PACK_READY && strcmp(wlang, st.pack_lang) != 0)
            off = appendf(buf, cap, off,
                "<p class=\"hint\"><b>This voice pack isn't in the language of these pages. Press Download again "
                "to get the pack for your language, if the project has one: the weather, the clock and the "
                "built-in messages are then spoken in it.</b></p>");
        if (st.pack == WEATHER_PACK_READY && st.pack_no_clock)
            off = appendf(buf, cap, off,
                "<p class=\"hint\"><b>This is the older voice pack: it has no words for the speaking clock "
                "(dial 6478 or 863). Press Update voice pack to get them (about 1 MB).</b></p>");
        if (st.pack_msg[0] && strncmp(st.pack_msg, "Failed", 6) == 0) {
            char em[sizeof(st.pack_msg) * 6];
            html_escape(st.pack_msg, em, sizeof(em));
            off = appendf(buf, cap, off, "<p class=\"hint\"><b>%s</b></p>", em);
        }
        const char *block = weather_pack_blocker();
        if (block && st.pack != WEATHER_PACK_READY) {
            off = appendf(buf, cap, off, "<p class=\"hint\"><b>%s</b></p>", block);
        } else if (s_viewer_signed_in) {
            off = appendf(buf, cap, off,
                "<form method=\"POST\" action=\"/weather\" class=\"settings-form\"><div class=\"toolbar sub\">"
                "<button type=\"submit\" name=\"action\" value=\"install\"%s>%s</button>%s</div></form>",
                st.pack == WEATHER_PACK_READY && !st.pack_no_clock ? "" : " class=\"primary\"",
                st.pack == WEATHER_PACK_READY ? (st.pack_no_clock ? "Update voice pack" : "Download again") : "Download voice pack",
                st.pack == WEATHER_PACK_READY
                    ? "<button type=\"submit\" name=\"action\" value=\"remove\" "
                      "onclick=\"return confirm('Remove the weather voice pack?')\">Remove</button>" : "");
        }
    }

    /* Settings. */
    char eplace[WEATHER_PLACE_MAX * 6];
    html_escape(c.place, eplace, sizeof(eplace));
    bool placed = c.lat != 0.0 || c.lon != 0.0;
    off = appendf(buf, cap, off,
        "</div><div><h3>Settings</h3>"
        "<form method=\"POST\" action=\"/weather\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"action\" value=\"save\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> Weather report on</label>"
        "<div class=\"statusrow\"><span class=\"label\">Place</span><span id=\"wxshow\">%s</span></div>"
        "<input type=\"hidden\" name=\"place\" id=\"wxplace\" value=\"%s\">"
        "<input type=\"hidden\" name=\"lat\" id=\"wxlat\" value=\"%.4f\">"
        "<input type=\"hidden\" name=\"lon\" id=\"wxlon\" value=\"%.4f\">"
        "<label>Find a place <input type=\"text\" id=\"wxq\" placeholder=\"a city or town\" "
        "onkeydown=\"if(event.key==='Enter'){event.preventDefault();wxSearch();}\"></label>"
        "<div class=\"toolbar sub\"><button type=\"button\" onclick=\"wxSearch()\">Search</button></div>"
        "<div id=\"wxres\" class=\"hint\"></div>",
        c.enabled ? " checked" : "", placed ? eplace : "none yet: search for one below", eplace, c.lat, c.lon);
    off = appendf(buf, cap, off,
        "<label>Temperatures <select name=\"units\" id=\"wxunits\">"
        "<option value=\"f\"%s>Fahrenheit</option><option value=\"c\"%s>Celsius</option></select></label>"
        "<p class=\"hint\">Picking a place sets this: Fahrenheit in the US, Celsius in most "
        "other countries. Change it if you prefer the other.</p>"
        "<p class=\"hint\" style=\"margin-bottom:0\">It reads out:</p>"
        "<label><input type=\"checkbox\" name=\"p_now\" value=\"1\"%s> Right now</label>"
        "<label><input type=\"checkbox\" name=\"p_today\" value=\"1\"%s> Today (in the evening: tonight's low)</label>"
        "<label><input type=\"checkbox\" name=\"p_tomorrow\" value=\"1\"%s> Tomorrow</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>",
        c.celsius ? "" : " selected", c.celsius ? " selected" : "",
        c.parts & WEATHER_PART_NOW ? " checked" : "", c.parts & WEATHER_PART_TODAY ? " checked" : "",
        c.parts & WEATHER_PART_TOMORROW ? " checked" : "");

    /* What it says now. */
    char text[512], etext[sizeof(text) * 2], when[48] = "";
    weather_report_text(text, sizeof(text), '\n');
    html_escape(text, etext, sizeof(etext));
    if (st.fetched) {
        struct tm lt;
        localtime_r(&st.fetched, &lt);
        strftime(when, sizeof(when), "forecast from %a %H:%M", &lt);
    }
    char emsg[sizeof(st.fetch_msg) * 6];
    html_escape(st.fetch_msg, emsg, sizeof(emsg));
    off = appendf(buf, cap, off, "</div><div><h3>What it says now</h3><p>");
    if (!c.enabled) off = appendf(buf, cap, off, "(the report is off)");
    else for (char *s = etext, *e; s; s = e) {      /* a piece at a time (<wbr>), so tr.js can translate each */
        e = strchr(s, '\n');
        if (e) *e++ = '\0';
        off = appendf(buf, cap, off, "%s%s", s, e ? " <wbr>" : "");
    }
    off = appendf(buf, cap, off, "</p><p class=\"hint\">%s%s%s</p>", when, st.fetch_msg[0] ? (when[0] ? "; last try: " : "Last try: ") : "",
        emsg);
    if (c.enabled && placed && s_viewer_signed_in)
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/weather\"><div class=\"toolbar sub\">"
            "<button type=\"submit\" name=\"action\" value=\"fetch\">Fetch now</button></div></form>");
    return appendf(buf, cap, off, "</div></div></div>");
}

/* POST /weather, action=save|install|remove|fetch. */
static esp_err_t weather_handler(httpd_req_t *req)
{
    char body[512] = "", action[12] = "";
    int len = recv_all(req, body, sizeof(body) - 1);
    if (len > 0) { body[len] = '\0'; form_field(body, "action", action, sizeof(action)); }
    if (!strcmp(action, "install")) {
        weather_install(NULL);
    } else if (!strcmp(action, "remove")) {
        weather_remove_pack();
    } else if (!strcmp(action, "fetch")) {
        weather_refresh();
    } else if (!strcmp(action, "save")) {
        weather_cfg_t c = weather_cfg();
        char v[WEATHER_PLACE_MAX * 3];
        c.enabled = form_field(body, "enabled", v, sizeof(v));
        if (form_field(body, "place", v, sizeof(v))) { strncpy(c.place, v, sizeof(c.place) - 1); c.place[sizeof(c.place) - 1] = 0; }
        if (form_field(body, "lat", v, sizeof(v))) c.lat = strtod(v, NULL);
        if (form_field(body, "lon", v, sizeof(v))) c.lon = strtod(v, NULL);
        if (form_field(body, "units", v, sizeof(v))) c.celsius = v[0] == 'c';
        c.parts = (form_field(body, "p_now", v, sizeof(v)) ? WEATHER_PART_NOW : 0) |
                  (form_field(body, "p_today", v, sizeof(v)) ? WEATHER_PART_TODAY : 0) |
                  (form_field(body, "p_tomorrow", v, sizeof(v)) ? WEATHER_PART_TOMORROW : 0);
        if (weather_set_cfg(&c) != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Couldn't save the weather settings.");
            return ESP_OK;
        }
    }
    /* Give a quick fetch a moment, so the page shows its result. */
    if (!strcmp(action, "fetch") || !strcmp(action, "save")) vTaskDelay(pdMS_TO_TICKS(2500));
    char to[12] = "";
    form_field(body, "to", to, sizeof(to));
    return redirect_to(req, strcmp(to, "timecalls") == 0 ? "/settings?tab=clock#timecalls" : "/settings?tab=clock#weather");
}

/* GET /api/weather -- the voice pack's download progress, for the card's poll. */
static esp_err_t weather_json_handler(httpd_req_t *req)
{
    weather_status_t st = weather_status();
    char json[96];
    snprintf(json, sizeof(json), "{\"pack\":%d,\"done\":%u,\"size\":%u,\"lang\":\"%s\"}", (int)st.pack,
             (unsigned)st.pack_done, (unsigned)st.pack_bytes, st.pack_lang);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/* The speaking clock (dial 6478 radio-station style, 863 telephone style): what each does, and the voice
 * pack they speak from (the weather report's pack, so the same download button). */
static int append_time_card(char *buf, size_t cap, int off, dialplan_entry_info_t *entries, size_t n)
{
    weather_status_t st = weather_status();
    off = appendf(buf, cap, off, "<div class=\"card wide\" id=\"timecalls\"><h2>Time calls</h2><div class=\"threecols\"><div><h3>Radio time station</h3>");
    for (size_t i = 0; i < n; i++)
        if (strcmp(entries[i].default_code, "6478") == 0) off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    off = append_hint(buf, cap, off,
        "Like the US time station WWV: a tick every second, a beep at each minute, and a voice before each "
        "beep saying the time.",
        "The voice says the 24-hour time in this board's time zone. Press any key or hang up to stop; after "
        "10 minutes you get the off-hook tone.");
    off = appendf(buf, cap, off, "</div><div><h3>Telephone time</h3>");
    for (size_t i = 0; i < n; i++)
        if (strcmp(entries[i].default_code, "863") == 0) off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    off = append_hint(buf, cap, off,
        "Like the old telephone time service: a voice tells the time every 10 seconds, then a beep.",
        "The same stopping rules: any key or hanging up, and the off-hook tone after 10 minutes.");
    off = appendf(buf, cap, off, "</div><div><h3>Voice pack</h3>");
    if (st.pack == WEATHER_PACK_INSTALLING) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Voice pack</span><span id=\"wxprog2\">downloading...</span></div>"
            "<progress id=\"wxbar2\" max=\"100\" value=\"0\" style=\"width:100%%\"></progress>"
            "<p class=\"hint\" id=\"wxnote2\"></p><script>setTimeout(wxPoll,1000);</script>");
    } else {
        bool ok = st.pack == WEATHER_PACK_READY && !st.pack_no_clock;
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Voice pack</span><span>%s</span></div>",
            ok ? "installed" : (st.pack == WEATHER_PACK_READY ? "installed, but an older one without the clock words" : "not installed"));
        off = append_hint(buf, cap, off,
            "The clock speaks the time from the same voice pack as the weather report (about 1 MB, downloaded once "
            "from the project's GitHub). Without it you hear only the ticks and tones.", NULL);
        const char *block = weather_pack_blocker();
        if (!ok && block) off = appendf(buf, cap, off, "<p class=\"hint\"><b>%s</b></p>", block);
        else if (!ok && s_viewer_signed_in)
            off = appendf(buf, cap, off,
                "<form method=\"POST\" action=\"/weather\" class=\"settings-form\"><input type=\"hidden\" name=\"to\" value=\"timecalls\">"
                "<div class=\"toolbar sub\"><button type=\"submit\" name=\"action\" value=\"install\" class=\"primary\">%s</button></div></form>",
                st.pack == WEATHER_PACK_READY ? "Update voice pack" : "Download voice pack");
        if (st.pack_msg[0] && strncmp(st.pack_msg, "Failed", 6) == 0) {
            char em[sizeof(st.pack_msg) * 6];
            html_escape(st.pack_msg, em, sizeof(em));
            off = appendf(buf, cap, off, "<p class=\"hint\"><b>%s</b></p>", em);
        }
    }
    return appendf(buf, cap, off, "</div></div></div>");
}

/* Timer (dial 846): what it asks, and what it says when it's up. */
static int append_timer_tab(char *buf, size_t cap, int off,
                             dialplan_entry_info_t *entries, size_t n)
{
    /* One wide card in three columns: what it does, the question, the message. */
    off = appendf(buf, cap, off, "<div class=\"card wide\" id=\"timer\"><h2>Timer</h2><div class=\"threecols\"><div>");
    for (size_t i = 0; i < n; i++) {
        if (strcmp(entries[i].default_code, "852") != 0) continue;
        off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    }
    off = append_hint(buf, cap, off,
        "Dial the timer code, then 1 or 2 digits for the minutes (0 cancels). When time is up "
        "the phone rings; lift the handset to hear the message.",
        "The question plays after the code. The message plays when you pick up the ringing "
        "phone, or at once if the handset is already up. It rings in the pattern set below, "
        "up to 4 times with an 18 second pause. Each line has its own timer, kept "
        "until the board restarts. Edit either text and use \"Save &amp; generate on server\" "
        "(with a VoIP provisioner) or <code>gen_prompt.py --sync</code>; until then the "
        "built-in recording plays.");
    off = append_ring_pattern_form(buf, cap, off, BOARD_RING_TIMER);
    off = appendf(buf, cap, off, "</div><div><h3>The question</h3>");
    off = append_prompt_field_rows(buf, cap, off, TIMER_PROMPT_NAME, "How many minutes for the timer?", 3);
    off = appendf(buf, cap, off, "</div><div><h3>When the timer is done</h3>");
    off = append_prompt_field_rows(buf, cap, off, TIMER_DONE_NAME, "Your timer is done.", 3);
    return appendf(buf, cap, off, "</div></div></div>");
}

/* Dial Codes tab: what a caller hears after dialing a number that doesn't exist. */
static int append_wrong_number_card(char *buf, size_t cap, int off)
{
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2><p class=\"hint\">%s</p>",
        i18n_str("wrongnum.title", "Wrong number"),
        i18n_str("wrongnum.hint",
                 "Dial a number that doesn't exist and the phone plays three rising tones, then this "
                 "message, then fast busy until you hang up."));
    off = append_prompt_field_rows(buf, cap, off, WRONG_NUMBER_CLIP, WRONG_NUMBER_DEFAULT_TEXT, 3);
    return appendf(buf, cap, off, "</div>");
}

static int append_record_tab(char *buf, size_t cap, int off,
                              dialplan_entry_info_t *entries, size_t n)
{
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>", i18n_str("record.title", "Record message"));
    for (size_t i = 0; i < n; i++) {
        if (strcmp(entries[i].default_code, "211") != 0) continue;
        off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
    }
    uint32_t max_ms = board_record_max_ms_get(120000);
    off = append_hint(buf, cap, off,
        i18n_str("record.hint_lead",
                 "Dial 211 to record a message; saved as an 8 kHz mono WAV."),
        i18n_str("record.hint_detail",
                 "If the prompt below is generated, it plays first, then a beep, then "
                 "recording starts. Speak, then hang up (or pause ~8 s / hit the max length "
                 "below, at which point recording just stops silently — no warning beeps). "
                 "Mention the time limit in the prompt text below if callers should know it up "
                 "front. The message is saved in "
                 "<a href=\"/recordings\">Recordings</a> / <a href=\"/settings?tab=storage\">"
                 "Settings &rarr; Storage</a>."));
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/record_max_ms\" class=\"settings-form\">"
        "<label>%s "
        "<input type=\"number\" name=\"seconds\" value=\"%u\" min=\"%u\" max=\"%u\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("record.max_length_label", "Max recording length (seconds)"),
        (unsigned)(max_ms / 1000),
        (unsigned)(BOARD_RECORD_MAX_MS_MIN / 1000), (unsigned)(BOARD_RECORD_MAX_MS_MAX / 1000),
        i18n_str("general.button.save", "Save"));
    off = append_prompt_field(buf, cap, off, RECORD_PROMPT_NAME, RECORD_PROMPT_TEXT);
    off = appendf(buf, cap, off, "</div>");
    return off;
}

static const char FW_CARD_JS[] =
"<script>(function(){var A=window.arFw,st=document.getElementById('fwstat'),"
"bt=document.getElementById('fwinstall'),sb=document.getElementById('fwstable'),nt=document.getElementById('fwnotes'),"
"ck=document.getElementById('fwcheck'),R=null,S=null;if(!A||!st)return;"
"function run(){st.textContent='Checking...';bt.style.display='none';sb.style.display='none';nt.textContent='';"
"A.check(function(e,r,s){if(e){st.textContent='Could not check ('+e.message+'). Is this browser online?';return;}"
"R=r;S=s;var cur=A.parse(A.ver),sl=s.image&&A.parse(s.latest);"
/* Go back to stable: this board runs a beta, or anything newer than the stable release. */
"if(sl&&cur&&s.latest!==A.ver&&!(r===s&&r.newer)&&(cur[3]<1e9||A.newer(cur,sl))){sb.textContent='Go back to stable '+s.latest;sb.style.display='';}"
"if(!r.image){st.textContent='Latest is '+r.latest+', but it has no build for this board ('+A.id+').';return;}"
"if(r.newer){st.textContent=r.latest+(r.beta?' (beta)':'')+' is available'+(r.dev?' (this is a development build)':'');"
"bt.textContent='Install '+r.latest;bt.style.display='';nt.textContent=r.manifest.notes||'';}"
"else st.textContent='Up to date ('+r.current+(A.beta?', beta channel':'')+')';});}"
"function go(res,first){bt.disabled=sb.disabled=ck.disabled=true;var old=A.ver;"
"var p=first?fetch('/autoupdate_set',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'chonly=1&ch=stable'}):Promise.resolve();"
"p.then(function(){A.install(res,function(f){st.textContent='Uploading... '+Math.round(f*100)+' percent';},function(e){"
"if(e){st.textContent='Failed: '+e.message;bt.disabled=sb.disabled=ck.disabled=false;return;}"
"st.textContent='Restarting...';var stop=A.bar(st,40);A.waitBack(old,function(changed,v){stop();"
"if(changed){st.textContent='Updated to '+v+'. Reloading...';setTimeout(function(){location.reload();},1500);}"
"else st.textContent=v?'The board came back on '+v+' (it rolled back, or the same version was installed).':"
"'The board did not come back within 2 minutes. Check it.';bt.disabled=sb.disabled=ck.disabled=false;});});},"
"function(){st.textContent='Could not switch the board to the stable channel.';bt.disabled=sb.disabled=ck.disabled=false;});}"
"ck.onclick=run;"
"bt.onclick=function(){if(!confirm('Install '+R.latest+' and restart the board? It goes back to this version "
"by itself if the new one fails to start.'))return;go(R,false);};"
"sb.onclick=function(){if(!confirm('Install the stable release '+S.latest+' in place of '+A.ver+' and restart? "
"The board also switches to the stable channel, so it stays there. Settings are kept.'))return;go(S,true);};"
"run();})();</script>";

/* Firmware version + OTA upload -- pushes a .bin (the exact same file
 * `idf.py build` already produces, that you'd otherwise flash over USB)
 * into the inactive OTA slot and reboots into it. See ota_upload_handler()
 * for the actual streaming write, partitions.csv for the two-slot layout,
 * and CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE (sdkconfig.defaults) for the
 * auto-revert safety net if the new image never confirms itself healthy.
 * USB flashing (`idf.py flash`) still works exactly as before, unchanged
 * -- this is an additional way to update, not a replacement, and is still
 * the only option for a board that's never been flashed at all. */
static int append_autoupdate_form(char *buf, size_t cap, int off)
{
    autoupdate_cfg_t cfg = autoupdate_get();
    off = appendf(buf, cap, off,
        "<hr class=\"sep\"><h3 id=\"autoupdate\">Keep this board up to date</h3>"
        "<form method=\"POST\" action=\"/autoupdate_set\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"on\" value=\"1\"%s> Install new releases automatically</label>"
        "<label>Update channel <select name=\"ch\">"
        "<option value=\"stable\"%s>Stable (recommended)</option>"
        "<option value=\"beta\"%s>Beta: test releases first, may have bugs</option></select></label>"
        "<label>Check and update at <select name=\"hour\">", cfg.enabled ? " checked" : "",
        cfg.beta ? "" : " selected", cfg.beta ? " selected" : "");
    for (int h = 0; h < 24; h++) {
        int h12 = h % 12 ? h % 12 : 12;
        off = appendf(buf, cap, off, "<option value=\"%d\"%s>%d:00 %s</option>", h,
                      h == cfg.hour ? " selected" : "", h12, h < 12 ? "am" : "pm");
    }
    off = appendf(buf, cap, off,
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button>"
        "<button type=\"submit\" name=\"now\" value=\"1\" formnovalidate "
        "title=\"Check GitHub now and, if a newer release is out for this board, install it and restart. "
        "This page may not answer for a minute while it checks\">"
        "Check and update now</button></div></form>");
    if (autoupdate_busy()) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Now</span><span>checking or installing...</span></div>"
            "<script>setTimeout(function(){location.reload();},4000);</script>");
    }
    if (autoupdate_status()[0]) {
        char esc[512];   /* status is plain text; quotes are the only thing escaped */
        html_escape(autoupdate_status(), esc, sizeof(esc));
        off = appendf(buf, cap, off,
            "<p class=\"hint\"><strong>Last automatic check:</strong> %s</p>", esc);
    }
    return append_hint(buf, cap, off,
        "Installs new releases overnight, at the hour you pick.",
        "It waits while a phone is in use, checks the download, and goes back to the old version "
        "if the new one doesn't start. A development build isn't replaced: install a release once "
        "with Check for updates and nightly updates start from there. The channel applies to Check "
        "for updates too. Beta gets test releases before they become stable, to help find bugs; "
        "when the stable release comes out the board moves onto it. If a beta misbehaves, "
        "Go back to stable (above) reinstalls the stable release and switches the channel back.");
}

/* POST /autoupdate_set -- on=1 (checkbox) hour=N ch=stable|beta [now=1].
 * chonly=1 ch=...: just the channel (Go back to stable), answered with 204. */
static esp_err_t autoupdate_set_handler(httpd_req_t *req)
{
    char body[96], on[4] = {0}, hour[6] = {0}, now[4] = {0}, ch[8] = {0}, chonly[4] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "on", on, sizeof(on));
    form_field(body, "hour", hour, sizeof(hour));
    form_field(body, "now", now, sizeof(now));
    form_field(body, "ch", ch, sizeof(ch));
    form_field(body, "chonly", chonly, sizeof(chonly));
    if (ch[0]) autoupdate_set_beta(strcmp(ch, "beta") == 0);
    if (chonly[0] == '1') {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }
    autoupdate_set(on[0] == '1', hour[0] ? atoi(hour) : 2);
    if (now[0] == '1') autoupdate_check_now();
    return redirect_to(req, "/settings?tab=hardware#autoupdate");
}

static int append_firmware_card(char *buf, size_t cap, int off)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    char built[48];
    snprintf(built, sizeof(built), "%s %s", app->date, app->time);

    /* "Revert to previous version" only makes sense -- and is only offered
     * -- when the *other* OTA slot actually holds a confirmed-good image
     * (ESP_OTA_IMG_VALID). A board that's only ever been flashed once, or
     * whose other slot is still ESP_OTA_IMG_NEW/PENDING_VERIFY/INVALID,
     * has nothing safe to fall back to -- esp_ota_mark_app_invalid_
     * rollback_and_reboot() would just fail, so there's no point offering
     * a button that can't work. This is a deliberate manual escape hatch
     * distinct from the automatic crash/hang rollback in app_main.c: that
     * one only catches a new image that never finishes booting; this one
     * is for "it booted fine but I don't want it" -- a field board that's
     * behaving worse after an update, someone unsure a change is safe. */
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t other_state = ESP_OTA_IMG_UNDEFINED;
    bool can_revert = other && running && other != running &&
        esp_ota_get_state_partition(other, &other_state) == ESP_OK &&
        other_state == ESP_OTA_IMG_VALID;

    char revert_form[768] = "";
    if (can_revert) {
        snprintf(revert_form, sizeof(revert_form),
            "<form method=\"POST\" action=\"/ota_revert\" class=\"settings-form\" "
            "onsubmit=\"return confirm('%s')\">"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"danger\">%s</button></div>"
            "</form>",
            i18n_str("firmware.revert_confirm",
                     "Revert to the previous firmware version and reboot right now?"),
            i18n_str("firmware.revert_button", "Revert to previous version"));
    }

    const bool layout_ok = ota_layout_current();
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span id=\"fwstat\">%s</span></div>"
        "<div class=\"toolbar sub\"><button type=\"button\" id=\"fwcheck\"%s>%s</button> "
        "<button type=\"button\" class=\"primary\" id=\"fwinstall\" style=\"display:none\"></button> "
        "<button type=\"button\" id=\"fwstable\" style=\"display:none\" "
        "title=\"Reinstall the current stable release in place of this beta or test build\"></button></div>"
        "<div id=\"fwnotes\" class=\"hint\"></div>%s"
        "<form method=\"POST\" action=\"/ota_upload\" enctype=\"multipart/form-data\" "
        "class=\"settings-form\" onsubmit=\"return confirm('%s')\">"
        "<label>%s <input type=\"file\" name=\"file\" accept=\".bin\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("firmware.title", "Firmware"),
        i18n_str("firmware.version_label", "Version"), app->version,
        i18n_str("firmware.built_label", "Built"), built,
        i18n_str("firmware.slot_label", "Running from"), running ? running->label : "?",
        i18n_str("firmware.updates_label", "Updates"),
        layout_ok ? "..." : i18n_str("firmware.old_layout_short",
                                      "Not available until this board is reflashed over USB once (see below)"),
        layout_ok ? "" : " disabled",
        i18n_str("firmware.check_button", "Check for updates"),
        layout_ok ? FW_CARD_JS : "",
        i18n_str("firmware.confirm",
                 "Upload this firmware image and reboot into it? Make sure it's a build of "
                 "this same board type — there's no way to check that before writing it."),
        i18n_str("firmware.file_label", "Firmware file (.bin, from idf.py build)"),
        i18n_str("firmware.button", "Upload and reboot"));
    /* The note about uploading by hand sits right under that form, then the revert button. */
    off = append_hint(buf, cap, off,
        i18n_str("firmware.hint_lead",
                 "Or upload a firmware file by hand: no USB cable needed."),
        i18n_str("firmware.hint_detail",
                 "Use the <code>build/rotary_phone_gateway.bin</code> that <code>idf.py build</code> "
                 "makes. It goes into the spare slot, and the board restarts into it; if it doesn't "
                 "start, the board returns to this version. USB flashing still works, and is how a "
                 "board is flashed the first time."));
    if (revert_form[0]) off = appendf(buf, cap, off, "%s", revert_form);
    if (layout_ok) off = append_autoupdate_form(buf, cap, off);
    if (!layout_ok) {
        char note[640];
        snprintf(note, sizeof(note),
            i18n_str("firmware.old_layout",
                     "This board still has the old flash layout: its firmware slots are %.2f MB, and "
                     "updates from the web page need the newer, larger ones. A layout change can't be "
                     "done over the air, so reflash this board over USB once (the flashing guide's "
                     "step 3; <code>firmware/bringup/flash_board.py</code> does it). Recordings, "
                     "clips and settings are kept. Uploading a file by hand below still works until "
                     "then."),
            (double)ota_slot_bytes() / (1024.0 * 1024.0));
        off = appendf(buf, cap, off, "<p class=\"hint warn-text\">%s</p>", note);
    }
    off = appendf(buf, cap, off, "</div>");
    return off;
}

/* "45 s", "12 min", "3 h 05 min" -- whole minutes alone read as "0 min" for
 * the short sleeps a quick test produces. */
static void fmt_duration(uint32_t secs, char *out, size_t len)
{
    if (secs < 60)        snprintf(out, len, "%lu s", (unsigned long)secs);
    else if (secs < 3600) snprintf(out, len, "%lu min", (unsigned long)(secs / 60));
    else if (secs < 2 * 86400) snprintf(out, len, "%lu h %02lu min", (unsigned long)(secs / 3600),
                                   (unsigned long)((secs / 60) % 60));
    else                  snprintf(out, len, "%lu d %lu h", (unsigned long)(secs / 86400),
                                   (unsigned long)((secs / 3600) % 24));
}

static int append_restarts_card(char *buf, size_t cap, int off)
{
        board_restart_stats_t rs;
        board_restart_stats_get(&rs);
        char last[64];
        if (!rs.brownouts) snprintf(last, sizeof(last), "%s", i18n_str("hardware.restarts.never", "never"));
        else if (rs.boots_since_brownout == 0) snprintf(last, sizeof(last), "%s", i18n_str("hardware.restarts.this_boot", "this start-up"));
        else snprintf(last, sizeof(last), i18n_str("hardware.restarts.ago", "%u start-up(s) ago"), (unsigned)rs.boots_since_brownout);
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>%s</h2>"
            "<p class=\"hint\">%s</p>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%u</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span class=\"pill%s\">%u</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%u</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%u</span></div>"
            "<form method=\"POST\" action=\"/power_warning\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"action\" value=\"clear\">"
            "<div class=\"toolbar sub\"><button type=\"submit\">%s</button></div></form>",
            i18n_str("hardware.restarts", "Restarts"),
            i18n_str("hardware.restarts.hint",
                     "Counted in flash, so they survive unplugging. A brownout means the power "
                     "supply dipped too low and the chip reset itself."),
            i18n_str("hardware.restarts.boots", "Start-ups"), (unsigned)rs.boots,
            i18n_str("hardware.restarts.brownouts", "Brownouts (power dipped)"),
            rs.brownouts ? " off" : " on", (unsigned)rs.brownouts,
            i18n_str("hardware.restarts.last_brownout", "Last brownout"), last,
            i18n_str("hardware.restarts.crashes", "Crashes"), (unsigned)rs.crashes,
            i18n_str("hardware.restarts.watchdogs", "Watchdog resets"), (unsigned)rs.watchdogs,
            i18n_str("hardware.restarts.clear", "Clear counts"));
    if (rs.last_crash[0]) {
        /* Worth sending with a bug report: the build, the task and the address. */
        off = appendf(buf, cap, off, "<p class=\"hint\"><strong>%s</strong> (", i18n_str("hardware.restarts.last_crash", "Last crash or hang"));
        off = appendf(buf, cap, off, i18n_str("hardware.restarts.ago", "%u start-up(s) ago"), (unsigned)rs.boots_since_crash);
        off = appendf(buf, cap, off, "): <code>%s</code></p>", rs.last_crash);
    }
    return appendf(buf, cap, off, "</div>");
}


/* The rotary dial test card's script. RT_ (the strings) is written just before it. */
static const char PULSE_TEST_JS[] =
"var rdT=0,rdLast='';"
"function rdEl(i){return document.getElementById(i);}"
"function rdShow(i,on){rdEl(i).hidden=!on;}"
"function rdLine(){return +rdEl('rdline').value;}"
"function rdPost(b){return fetch('/test/pulse',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
".then(function(r){return r.json();}).then(function(d){if(d.ok){if(b=='action=save')rdLast='saved';rdPoll();}"
"else rdEl('rdmsg').textContent=d.reason=='mem'?RD.mem:d.reason=='onhook'?RD.pickup:RD.busy;return d;})"
".catch(function(){rdEl('rdmsg').textContent=RD.unreach;});}"
"function rdStart(){rdShow('rdres',false);rdShow('rdlog',false);rdEl('rdmsg').textContent='';rdLast='';rdPost('action=start&line='+rdLine());}"
"function rdCopy(){var t=rdEl('rdlog'),ok=false;t.hidden=false;t.focus();t.select();t.setSelectionRange(0,t.value.length);"
"try{ok=!!t.value&&document.execCommand('copy');}catch(e){}rdEl('rdmsg').textContent=ok?RD.copied:RD.nocopy;}"
"function rdLim(t){return RD.lim.replace('%1',t.min).replace('%2',t.max).replace('%3',t.gap);}"
"function rdRows(d){var b=rdEl('rdtab');b.textContent='';d.steps.forEach(function(k){var r=b.insertRow(),w=k.d||10;"
"[k.d,!k.n?RD.skipped:k.cur,!k.n?'-':k.rec,k.ok?k.bmin+'-'+k.bmax+' ms':k.n?RD.miss:'-']"
".forEach(function(t,i){var c=r.insertCell();c.textContent=t;if(i==1&&k.n&&k.cur!=w)c.style.fontWeight='700';});});}"
"function rdSummary(d){var s='Rotary dial test report\\nFirmware: '+d.fw+'\\nResult: '+d.verdict+'\\nPhone (make, model, country): \\n\\n';"
"s+='breaks '+d.bmin+'-'+d.bmax+' ms (avg '+d.bavg+'), makes '+d.mmin+'-'+d.mmax+' ms (avg '+d.mavg+'), '+(d.pps/10)+' pulses/s, break '+d.pct+'%, bounce up to '+d.bounce+' ms\\n';"
"s+='limits in use: '+rdLim(d.cur)+'\\nrecommended:   '+rdLim(d.rec)+'\\n\\ndigit breaks counted recommended pulse-ms\\n';"
"d.steps.forEach(function(k){s+=k.d+' '+k.n+' '+k.cur+' '+k.rec+' '+(k.ok?k.bmin+'-'+k.bmax:'-')+'\\n';});return s;}"
"function rdDone(d){rdRows(d);rdShow('rdres',true);rdShow('rdsave',d.can_save);"
"var m=d.verdict=='good'?RD.good:d.verdict=='tuned'?RD.tuned:d.verdict=='slow'?RD.slow:RD.unclear;"
"if(!d.can_save&&rdLast=='saved')m=RD.saved;rdEl('rdmsg').textContent=m;"
"rdEl('rdsum').textContent=d.good?RD.sum.replace('%1',d.bmin+'-'+d.bmax).replace('%2',d.mmin+'-'+d.mmax).replace('%3',d.pps/10)"
".replace('%4',rdLim(d.cur)).replace('%5',rdLim(d.rec)):'';"
"var s=rdSummary(d);rdEl('rdlog').value=s;"
"rdEl('rdissue').href='https://github.com/InaccurateLabs/Analog-Redial/issues/new?title='+encodeURIComponent('Rotary dial test report ('+d.verdict+')')+'&body='+encodeURIComponent(s);}"
"function rdPoll(){clearTimeout(rdT);fetch('/api/pulse_test').then(function(r){return r.json();}).then(function(d){"
"var run=d.state=='running';rdShow('rdkey',run);rdShow('rdskip',run);rdShow('rdstop',run);rdShow('rdstart',!run);"
"var l=rdLine();rdShow('rdstd',!!d.tuned[l]&&!run);"
"if(run){rdEl('rdbig').textContent=d.digit;rdEl('rdstep').textContent=RD.step.replace('%1',d.step).replace('%2',d.total);"
"rdEl('rdmsg').textContent='';rdLast=rdLast||'run';}"
"else if(d.state=='done'){rdDone(d);}"
"else if(d.state=='stopped'&&rdLast=='run'){rdEl('rdmsg').textContent=RD.stopped;rdLast='';}"
"else if(d.tuned[l]&&!rdEl('rdmsg').textContent){rdEl('rdmsg').textContent=RD.std.replace('%1',rdLim(d.lim[l]));}"
"if(run)rdT=setTimeout(rdPoll,250);}).catch(function(){rdT=setTimeout(rdPoll,1000);});}"
"rdEl('rdline').addEventListener('change',function(){rdEl('rdmsg').textContent='';rdPoll();});rdPoll();</script>";

/* The touch-tone test card's script. DT (the strings) is written just before it. */
static const char DTMF_TEST_JS[] =
"var dtT=0,dtLast='';"
"function dtEl(i){return document.getElementById(i);}"
"function dtShow(i,on){dtEl(i).hidden=!on;}"
"function dtLine(){return +dtEl('dtline').value;}"
"function dtPost(b){return fetch('/test/dtmf',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
".then(function(r){return r.json();}).then(function(d){if(d.ok){if(b=='action=save')dtLast='saved';dtPoll();}"
"else dtEl('dtmsg').textContent=d.reason=='mem'?DT.mem:d.reason=='onhook'?DT.pickup:DT.busy;return d;})"
".catch(function(){dtEl('dtmsg').textContent=DT.unreach;});}"
"function dtStart(){dtShow('dtres',false);dtShow('dtlog',false);dtEl('dtlog').value='';dtEl('dtmsg').textContent='';dtLast='';dtPost('action=start&line='+dtLine());}"
"function dtCopy(){var t=dtEl('dtlog'),ok=false;t.hidden=false;t.focus();t.select();t.setSelectionRange(0,t.value.length);"
"try{ok=!!t.value&&document.execCommand('copy');}catch(e){}dtEl('dtmsg').textContent=ok?DT.copied:DT.nocopy;}"
"function dtStd(){dtPost('action=std&line='+dtLine());}"
"function dtRows(d){var b=dtEl('dttab');b.textContent='';d.keys.forEach(function(k){var r=b.insertRow();"
"var bad=k.n&&k.std<60;[k.k,!k.n?DT.skipped:(k.h||'-')+(k.s&&k.s!=k.k?' ('+k.s+'?)':''),k.n?k.std+'%':'-',k.n?k.rec+'%':'-']"
".forEach(function(t,i){var c=r.insertCell();c.textContent=t;if(bad&&i==2)c.style.fontWeight='700';});});}"
"function dtSummary(d){var s='Touch-tone test report\\nFirmware: '+d.fw+'\\nResult: '+d.verdict+'\\n\\nkey heard standard tuned twist\\n';"
"d.keys.forEach(function(k){s+=k.k+' '+(k.h||'-')+' '+(k.n?k.std+'% '+k.rec+'% '+(k.tw/10)+'dB':'not tested')+'\\n';});"
"return s+'\\n'+DT.attach+'\\n';}"
"function dtDone(d){dtRows(d);dtShow('dtres',true);dtShow('dtsave',d.can_save);dtShow('dtrep',d.report);dtShow('dtcopy',d.report);"
"if(d.report&&!dtEl('dtlog').value)fetch('/dtmf_report.txt').then(function(r){return r.text();}).then(function(x){dtEl('dtlog').value=x;});"
"var m=d.verdict=='good'?DT.good:d.verdict=='tuned'?DT.tuned:d.verdict=='partial'?DT.partial:DT.none;"
"if(!d.can_save&&dtLast=='saved')m=DT.saved;if(d.clipped)m+=' '+DT.clip;if(!d.report)m+=' '+DT.nosave;dtEl('dtmsg').textContent=m;"
"var s=dtSummary(d),su=encodeURIComponent('Touch-tone test report ('+d.verdict+')'),bo=encodeURIComponent(s);"
"var g=dtEl('dtissue');dtShow('dtissue',d.report);g.href='https://github.com/InaccurateLabs/Analog-Redial/issues/new?title='+su+'&body='+bo;}"
"function dtPoll(){clearTimeout(dtT);fetch('/api/dtmf_test').then(function(r){return r.json();}).then(function(d){"
"var run=d.state=='running',work=d.state=='analyzing';dtShow('dtkey',run);dtShow('dtskip',run);dtShow('dtstop',run);"
"dtShow('dtstart',!run&&!work);"
"var l=dtLine();dtShow('dtstd',!!d.tuned[l]&&!run);"
"if(run){var k=d.phase=='press'||d.phase=='hold';dtEl('dtphase').textContent=DT[d.phase];dtEl('dtbig').textContent=k?d.key:'';"
"dtEl('dtstep').textContent=DT.step.replace('%1',d.step).replace('%2',d.total);dtEl('dtmsg').textContent='';dtLast=dtLast||'run';}"
"else if(work){dtEl('dtmsg').textContent=DT.work;}"
"else if(d.state=='done'){dtDone(d);}"
"else if(d.state=='stopped'&&dtLast=='run'){dtEl('dtmsg').textContent=DT.stopped;dtLast='';}"
"else if(d.tuned[l]&&!dtEl('dtmsg').textContent){dtEl('dtmsg').textContent=DT.std;}"
"if(run||work)dtT=setTimeout(dtPoll,250);}).catch(function(){dtT=setTimeout(dtPoll,1000);});}"
"dtEl('dtline').addEventListener('change',dtPoll);dtPoll();</script>";

static int append_hardware_tab(char *buf, size_t cap, int off)
{
    char hw[64], serial[16];
    board_hardware_str(hw, sizeof(hw));
    board_serial_str(serial, sizeof(serial));
    board_codec_t detected = board_detected_codec();

    uint32_t flash_bytes = 0;
    esp_flash_get_size(NULL, &flash_bytes);
    size_t ram_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t ram_free  = esp_get_free_heap_size();
    size_t ram_used  = (ram_total > ram_free) ? ram_total - ram_free : 0;
    size_t st_cap  = storage_cap_bytes();
    size_t st_used = storage_used_bytes();
    size_t st_free = (st_cap > st_used) ? st_cap - st_used : 0;

    /* microSD row: only shown at all if this board is even configured for
     * it (board_hw_config_get().has_microsd -- a 2-line board, or a 1-line
     * board still on the safe unconfirmed default, has no SD tradeoff to
     * report on). Distinguishes "configured but no card detected" from
     * "present" explicitly, rather than just folding it into the Storage
     * row's existing "(SD)" suffix -- that suffix already means "SD is
     * primary right now," which says nothing when it isn't. */
    char sd_row[160] = "";
    if (board_hw_config_get().has_microsd) {
        if (storage_sd_present()) {
            char sdc[16];
            snprintf(sd_row, sizeof(sd_row),
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span class=\"pill on\">%s %s</span></div>",
                i18n_str("hardware.microsd", "microSD"),
                i18n_str("hardware.microsd.present", "present,"),
                fmt_bytes(storage_cap_bytes_sd(), sdc, sizeof(sdc)));
        } else {
            snprintf(sd_row, sizeof(sd_row),
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span class=\"pill off\">%s</span></div>",
                i18n_str("hardware.microsd", "microSD"),
                i18n_str("hardware.microsd.absent", "not detected — inserted &amp; FAT-formatted?"));
        }
    }

    if (board_type_mismatch()) {
        char recorded[16];
        board_type_recorded(recorded, sizeof(recorded));
        char confirm_msg[300];
        snprintf(confirm_msg, sizeof(confirm_msg),
            i18n_str("hardware.board_type_confirm",
                     "Confirm this board is really %s now (was %s)? Only do this if the "
                     "hardware itself genuinely changed — if you flashed the wrong firmware "
                     "by mistake, reflash the correct build instead."),
            board_pcb_variant_name(), recorded[0] ? recorded : "(unknown)");
        off = appendf(buf, cap, off,
            "<div class=\"card wide\"><h2>%s</h2>"
            "<p class=\"hint warn-text\">%s</p>"
            "<form method=\"POST\" action=\"/board_type_confirm\" class=\"settings-form\" "
            "onsubmit=\"return confirm('%s')\">"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"danger\">%s</button></div>"
            "</form></div>",
            i18n_str("hardware.board_type_mismatch_title", "Board type mismatch"),
            i18n_str("hardware.board_type_mismatch_hint",
                     "This is only safe to confirm if this physical board genuinely is the type "
                     "this firmware was built for — e.g. old hardware retired and replaced with "
                     "a different variant. If this firmware just got flashed onto the wrong "
                     "board by mistake, reflash the correct build instead of confirming."),
            confirm_msg,
            i18n_str("hardware.board_type_confirm_button", "Confirm board type changed"));
    }

    char fl[16], ru[16], rf[16], su[16], sf[16];
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span><code>%s</code></span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>ESP-IDF %s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s / %s</span></div>"
        "%s"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span>%s / %s%s</span></div>",
        i18n_str("hardware.title", "Hardware"),
        i18n_str("hardware.type", "Type"), hw,
        i18n_str("hardware.codec_detected", "Codec (detected)"), board_codec_name(detected),
        i18n_str("hardware.serial", "Serial (chip MAC)"), serial,
        i18n_str("hardware.firmware", "Firmware"), esp_get_idf_version(),
        i18n_str("hardware.flash_total", "Flash (total)"), fmt_bytes(flash_bytes, fl, sizeof(fl)),
        i18n_str("hardware.ram", "RAM used / free"),
        fmt_bytes(ram_used, ru, sizeof(ru)), fmt_bytes(ram_free, rf, sizeof(rf)), sd_row,
        i18n_str("hardware.storage", "Storage used / free"),
        fmt_bytes(st_used, su, sizeof(su)), fmt_bytes(st_free, sf, sizeof(sf)),
        storage_using_sd() ? " (SD)" : "");
    off = append_hint(buf, cap, off,
        i18n_str("hardware.hint_lead",
                 "Type and Serial are fixed per board; Storage is whichever backend is "
                 "primary."),
        i18n_str("hardware.hint_detail",
                 "Type is fixed at build time (<code>CONFIG_BOARD_TYPE_*</code>) since GPIO "
                 "routing is per-PCB; the detected codec is probed live on the I2C bus and warns "
                 "in the log if it disagrees. Serial is the factory MAC — unique per chip, "
                 "survives reflash. Flash is the whole chip; Storage is whichever backend is "
                 "primary (the microSD card above, if present, otherwise internal flash) — see "
                 "<a href=\"/settings?tab=storage\">Settings &rarr; Storage</a> for both listed "
                 "separately. RAM is live internal heap. Uptime/WiFi are on the <a href=\"/\">"
                 "Status</a> page."));
    off = appendf(buf, cap, off, "</div>");

    off = append_firmware_card(buf, cap, off);
    off = append_hw_config_tab(buf, cap, off);   /* Board hardware: what's fitted (was on General) */

    idle_power_cfg_t ip = idle_power_get();
    char ip_status[64];
    if (ip.enabled) {
        snprintf(ip_status, sizeof(ip_status), i18n_str("idlepower.status_on", "on, after %u min (%s)"),
                 (unsigned)ip.minutes,
                 ip.max_savings ? i18n_str("idlepower.max_savings", "max savings")
                                : i18n_str("idlepower.balanced", "balanced"));
    } else {
        snprintf(ip_status, sizeof(ip_status), "%s", i18n_str("general.offhook.status_off", "off"));
    }
    char opt_balanced[48], opt_max_savings[48];
    snprintf(opt_balanced, sizeof(opt_balanced), i18n_str("idlepower.opt_balanced", "Balanced (~%dms delay)"),
             IDLE_POWER_INTERVAL_MS_BALANCED + 80);
    snprintf(opt_max_savings, sizeof(opt_max_savings),
             i18n_str("idlepower.opt_max_savings", "Max savings (~%dms delay)"),
             IDLE_POWER_INTERVAL_MS_MAX_SAVINGS + 80);
    /* Live state. Loading this page is itself a web request, which counts as
     * activity and wakes the board, so "asleep" is almost never what a page
     * can see -- say what it was doing just before instead. */
    idle_power_status_t ips = idle_power_status();
    char ip_now[160], d1[24], d2[24];
    const char *ip_now_pill = "off";
    switch (ips.state) {
        case IDLE_POWER_ASLEEP:
            ip_now_pill = "on";
            fmt_duration(ips.secs_asleep_now, d1, sizeof(d1));
            snprintf(ip_now, sizeof(ip_now), i18n_str("idlepower.now_asleep", "In low-power mode (%s)"), d1);
            break;
        case IDLE_POWER_COUNTING:
            fmt_duration(ips.secs_until_sleep, d2, sizeof(d2));
            if (ips.woken_by_web && ips.sleep_count > 0) {
                fmt_duration(ips.last_sleep_s, d1, sizeof(d1));
                snprintf(ip_now, sizeof(ip_now),
                         i18n_str("idlepower.now_woken", "Awake — loading this page woke it from %s "
                                                          "in low-power; sleeps again in %s"), d1, d2);
            } else {
                snprintf(ip_now, sizeof(ip_now),
                         i18n_str("idlepower.now_counting", "Awake, idle — low-power in %s"), d2);
            }
            break;
        case IDLE_POWER_IN_USE:
            snprintf(ip_now, sizeof(ip_now), "%s",
                     i18n_str("idlepower.now_in_use", "Awake — a line is in use"));
            break;
        default:
            snprintf(ip_now, sizeof(ip_now), "%s",
                     i18n_str("idlepower.now_disabled", "Idle sleep off (the options below still apply)"));
            break;
    }
    char ip_total[96] = "";
    if (ips.uptime_s > 0 && ips.sleep_count > 0) {
        fmt_duration(ips.total_asleep_s, d1, sizeof(d1));
        snprintf(ip_total, sizeof(ip_total),
                 i18n_str("idlepower.total", "%s (%lu%% of uptime), %lu times since boot"), d1,
                 (unsigned long)((uint64_t)ips.total_asleep_s * 100 / ips.uptime_s),
                 (unsigned long)ips.sleep_count);
    }

    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>",
        i18n_str("idlepower.title", "Low-power idle mode"),
        i18n_str("general.current", "Current"), ip_status,
        i18n_str("idlepower.now_label", "Right now"), ip_now_pill, ip_now);
    if (ip_total[0]) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>",
            i18n_str("idlepower.total_label", "Time in low-power"), ip_total);
    }
    if (ip.pause_audio) {
        /* Like the "Right now" row, this page's own request can't un-pause
         * audio (only an audio user can), so this one IS a live reading. */
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span class=\"pill %s\">%s</span></div>",
            i18n_str("idlepower.audio_label", "Audio processing"),
            ips.audio_paused ? "on" : "off",
            ips.audio_paused ? i18n_str("idlepower.audio_paused", "paused (all phones hung up)")
                             : i18n_str("idlepower.audio_running", "running"));
    }

    /* BT401 only: its idle mode is a real radio-off (the BM64 has no equivalent here). */
    char bt_sleep_html[900] = "";
    if (bt_companion_module() == BOARD_BT_BT401) {
        static const uint8_t hours[] = { 0, 1, 4, 8, 24 };
        uint8_t cur = bt_companion_sleep_hours_get();
        int o = snprintf(bt_sleep_html, sizeof(bt_sleep_html),
            "<label id=\"bt-sleep\">%s<select name=\"bt_sleep_h\">",
            i18n_str("idlepower.bt_sleep_label", "Bluetooth sleeps after no phone connected for"));
        for (size_t i = 0; i < sizeof(hours) && o < (int)sizeof(bt_sleep_html); i++) {
            char lbl[16];
            if (hours[i]) snprintf(lbl, sizeof(lbl), "%u h", (unsigned)hours[i]);
            else snprintf(lbl, sizeof(lbl), "%s", i18n_str("idlepower.bt_sleep_never", "never"));
            o += snprintf(bt_sleep_html + o, sizeof(bt_sleep_html) - o, "<option value=\"%u\"%s>%s</option>",
                          (unsigned)hours[i], hours[i] == cur ? " selected" : "", lbl);
        }
        if (o < (int)sizeof(bt_sleep_html)) {
            snprintf(bt_sleep_html + o, sizeof(bt_sleep_html) - o, "</select></label><p class=\"hint\">%s</p>",
                i18n_str("idlepower.bt_sleep_hint",
                    "Turns the Bluetooth module's radio off (about 7 mA instead of 30) when no phone has "
                    "been connected that long. Lifting a handset, an incoming VoIP call or Start pairing "
                    "turns it back on. While it sleeps your phone can't reconnect, so its calls don't "
                    "ring here. Pros and cons on the <a href=\"/settings?tab=bluetooth\">Bluetooth</a> tab."));
        }
    }

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/idle_power\" class=\"settings-form\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> %s</label>"
        "<label>%s "
        "<input type=\"number\" name=\"minutes\" value=\"%u\" min=\"%d\" max=\"%d\" required></label>"
        "<label>%s"
        "<select name=\"max_savings\">"
        "<option value=\"0\"%s>%s</option>"
        "<option value=\"1\"%s>%s</option>"
        "</select></label>"
        "<label><input type=\"checkbox\" name=\"pause_audio\" value=\"1\"%s> %s</label>"
        "<label><input type=\"checkbox\" name=\"cpu_scale\" value=\"1\"%s> %s</label>"
        "%s"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        ip.enabled ? " checked" : "", i18n_str("general.offhook.enabled", "Enabled"),
        i18n_str("idlepower.minutes_label", "Minutes idle before sleeping"),
        (unsigned)ip.minutes, IDLE_POWER_MINUTES_MIN, IDLE_POWER_MINUTES_MAX,
        i18n_str("idlepower.preset_label", "Duty-cycle preset"),
        !ip.max_savings ? " selected" : "", opt_balanced,
        ip.max_savings ? " selected" : "", opt_max_savings,
        ip.pause_audio ? " checked" : "",
        i18n_str("idlepower.pause_audio", "Pause audio processing while every phone is hung up "
                                         "(resumes on pickup)"),
        ip.cpu_scale ? " checked" : "",
        i18n_str("idlepower.cpu_scale", "Slow the CPU clock to 80 MHz between tasks (full speed "
                                       "whenever there's work to do)"),
        bt_sleep_html,
        i18n_str("general.button.save", "Save"));

    char idlepower_hint[160], idlepower_more[520];
    snprintf(idlepower_hint, sizeof(idlepower_hint),
        i18n_str("idlepower.hint_short",
                 "Saves about %.2f&nbsp;W. The first pickup after %u idle minutes can take up to ~%d&nbsp;ms."),
        (double)idle_power_estimated_savings_w(), (unsigned)ip.minutes, idle_power_worst_case_latency_ms());
    snprintf(idlepower_more, sizeof(idlepower_more),
        i18n_str("idlepower.hint",
                 "Fully responsive for the rest of that call and for %u minutes after. Both presets "
                 "use the same idle-time trigger; only the delay/savings tradeoff while asleep "
                 "changes, so it's safe to switch and compare without waiting out the idle timer "
                 "again."),
        (unsigned)ip.minutes);
    off = append_hint(buf, cap, off, idlepower_hint, idlepower_more);
    off = appendf(buf, cap, off, "</div>");

    /* Ring frequency, per line */
    {
        const uint8_t *rf_hz;
        int rf_n = telephony_ring_test_freqs(&rf_hz);
        off = appendf(buf, cap, off, "<div class=\"card\"><h2>%s</h2>",
                      i18n_str("hardware.ring_hz.title", "Ring frequency"));
        for (int l = 0; l < board_hw_config_get().num_lines; l++) {
            uint8_t cur = board_ring_hz_get(l);
            off = appendf(buf, cap, off,
                "<form method=\"POST\" action=\"/ring_freq\" class=\"settings-form\">"
                "<input type=\"hidden\" name=\"line\" value=\"%d\">"
                "<label>%s %d</label><div class=\"toolbar sub\"><select name=\"hz\">",
                l, i18n_str("diag.test.line", "Line"), l + 1);
            for (int i = 0; i < rf_n; i++)
                off = appendf(buf, cap, off, "<option value=\"%d\"%s>%d Hz</option>",
                              rf_hz[i], rf_hz[i] == cur ? " selected" : "", rf_hz[i]);
            off = appendf(buf, cap, off, "</select><button type=\"submit\">%s</button></div></form>",
                          i18n_str("hardware.ring_hz.save", "Save"));
        }
        off = appendf(buf, cap, off, "<p class=\"hint\">%s</p></div>",
            i18n_str("hardware.ring_hz.hint",
                     "Most phones ring at 20 Hz. If a phone rings weakly or not at all, run the "
                     "Ring frequency test on the <a href=\"/settings?tab=diag\">Diagnostics</a> "
                     "tab, then save the frequency where its bell is loudest. Every ring on that "
                     "line uses it, right away and after a reboot."));
    }

    return off;
}

/* Settings -> Hardware: Reset WiFi and factory reset, last on the tab. */
static int append_reset_card(char *buf, size_t cap, int off)
{
    char setup_ap[33], setup_ap_esc[100];
    wifi_setup_ap_name(setup_ap, sizeof(setup_ap));
    html_escape(setup_ap, setup_ap_esc, sizeof(setup_ap_esc));
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/wifi_reprovision\" class=\"settings-form\" "
        "onsubmit=\"return confirm('%s')\">"
        "<label><input type=\"checkbox\" name=\"clear_name\" value=\"1\"> %s</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">%s\xe2\x80\xa6</button></div>"
        "</form>",
        i18n_str("reset.title", "Reset"),
        i18n_str("reset.wifi.confirm",
                 "Forget all saved WiFi networks and reboot into setup mode? Hardware "
                 "settings, dial codes, prompts and audio are kept."),
        i18n_str("reset.wifi.clear_name", "Also reset the board name to <code>phone</code>"),
        i18n_str("reset.wifi.button", "Reset WiFi"));
    off = append_hint(buf, cap, off,
        i18n_str("reset.wifi.hint_lead",
                 "Forgets WiFi and starts the setup network, for moving the board. Giving it "
                 "away? Tick the box too, so it comes back as <code>phone.local</code>."),
        i18n_str("reset.wifi.hint_detail",
                 "Keeps the board name unless the box is ticked, plus the hardware settings "
                 "(lines, microSD, Bluetooth), dial codes, prompts and audio, recordings, the "
                 "setup password and the self-test history. After "
                 "the reboot the board broadcasts its setup network; whoever powers it up next "
                 "joins that network and enters their WiFi. Locked out of this page? Hold the "
                 "<b>BOOT</b> button for 3&nbsp;seconds <em>while it's already running</em> to "
                 "get the setup network without forgetting anything (not during power-on, "
                 "which puts the chip in USB flashing mode)."));
    off = appendf(buf, cap, off,
        "<p class=\"hint\">Setup network: <code>%s</code>.</p>",
        setup_ap_esc);
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/factory_reset\" class=\"settings-form\" "
        "onsubmit=\"return confirm('%s')\">"
        "<input type=\"hidden\" name=\"confirm\" value=\"reset\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"danger\">"
        "%s\xe2\x80\xa6</button></div>"
        "</form>"
        "<p class=\"hint\">%s</p>"
        "</div>",
        i18n_str("reset.factory.confirm",
                 "Reset ALL settings to factory defaults and reboot? This clears WiFi, board "
                 "name, dial codes, VoIP, and every other saved setting. Uploaded audio and "
                 "recordings are NOT deleted. This cannot be undone."),
        i18n_str("reset.factory.button", "Reset to factory settings"),
        i18n_str("reset.factory.hint",
                 "Erases every saved setting and restarts as a new board. Uploaded audio and "
                 "recordings are <strong>not</strong> deleted." HINT_FOLD
                 "To hand a set-up board to someone, use Reset WiFi above instead: it keeps what "
                 "you set up. For a truly clean board, delete the files under Settings "
                 "\xe2\x86\x92 Storage first." HINT_FOLD_END));

    return off;
}

/* Friendly label + one-line description for a partition, by its
 * partitions.csv label -- everything else (a partition added later without
 * updating this list) just shows its raw label instead, not an error. */
static const char *partition_friendly_name(const char *label)
{
    if (strcmp(label, "nvs") == 0)       return i18n_str("memmap.nvs", "Settings (NVS)");
    if (strcmp(label, "phy_init") == 0)  return i18n_str("memmap.phy_init", "WiFi radio calibration data");
    if (strcmp(label, "factory") == 0)   return i18n_str("memmap.app", "App code");
    if (strcmp(label, "storage") == 0)   return i18n_str("memmap.storage", "Storage (recordings/uploads)");
    if (strcmp(label, "bundled") == 0)   return i18n_str("memmap.bundled", "Bundled assets (built-in clips)");
    return label;
}

/* Live flash/RAM breakdown -- every number here is read from the running
 * device (esp_partition_find() walks the actual flashed partition table,
 * not a copy of partitions.csv baked in here), so it stays correct even if
 * that file changes later without anyone updating this card. Answers "how
 * full is each partition" and "would an Nmb flash chip fit this layout"
 * with real numbers instead of a guess. */
static int append_memory_map_card(char *buf, size_t cap, int off)
{
    size_t ram_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t ram_free  = esp_get_free_heap_size();
    size_t ram_used  = (ram_total > ram_free) ? ram_total - ram_free : 0;
    uint32_t flash_bytes = 0;
    esp_flash_get_size(NULL, &flash_bytes);

    /* Separate buffers, not one reused across calls -- fmt_bytes() calls as
     * sibling arguments to the same snprintf() run in an unspecified order,
     * so a shared buffer can end up holding the LAST call's text by the
     * time snprintf reads an EARLIER %s from it (a real, if cosmetic, bug
     * this card shipped with initially: RAM total showed the flash size). */
    char ru[16], rt[16], ft[16];
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span>%s / %s %s (%u%%)</span></div>"
        "<div class=\"membar\"><div class=\"membarfill\" style=\"width:%u%%\"></div></div>"
        "<div class=\"statusrow\" style=\"margin-top:10px\">"
        "<span class=\"label\">%s</span><span>%s</span></div>",
        i18n_str("memmap.title", "Memory map"),
        i18n_str("memmap.ram", "RAM"),
        fmt_bytes(ram_used, ru, sizeof(ru)), fmt_bytes(ram_total, rt, sizeof(rt)),
        i18n_str("memmap.used", "used"),
        ram_total ? (unsigned)(100ULL * ram_used / ram_total) : 0,
        ram_total ? (unsigned)(100ULL * ram_used / ram_total) : 0,
        i18n_str("hardware.flash_total", "Flash (total)"), fmt_bytes(flash_bytes, ft, sizeof(ft)));

    /* Walk every partition actually in the flashed table ONCE, copying what
     * we need out -- partition.c's esp_partition_next() invalidates every
     * existing copy of the iterator it's called on AND already releases it
     * internally the moment it reaches the end of the list (see
     * esp_partition_next()'s "it->next_item == NULL" branch in partition.c),
     * returning NULL only after that free. So this loop's own `it` is
     * already gone by the time it terminates normally -- an extra
     * esp_partition_iterator_release(it) after the loop double-frees it
     * (this crashed with a TLSF double-free assert the first two times
     * around: once from re-walking `it` a second time in a separate loop,
     * then again from this). Don't call release() at all here; the loop
     * already owns that. Collecting into this small fixed array up front
     * also means nothing needs `it` again afterward anyway -- there are
     * only ever a handful of partitions. */
    esp_partition_t parts[MEMORY_MAP_MAX_PARTS];
    size_t n_parts = 0;
    uint32_t allocated = 0;
    uint32_t lowest_addr = flash_bytes;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (esp_partition_iterator_t cur = it; cur; cur = esp_partition_next(cur)) {
        const esp_partition_t *p = esp_partition_get(cur);
        allocated += p->size;
        if (p->address < lowest_addr) lowest_addr = p->address;
        if (n_parts < MEMORY_MAP_MAX_PARTS) parts[n_parts++] = *p;
    }
    if (lowest_addr > 0 && lowest_addr < flash_bytes) allocated += lowest_addr;

    /* Rows in order of size and interest: both app slots together, then the
     * other big partitions largest first, then settings (NVS). Everything
     * small (bootloader + partition table, OTA data, radio calibration) is
     * folded into one "Other" row at the end. */
    const esp_partition_t *running = esp_ota_get_running_partition();
    size_t order[MEMORY_MAP_MAX_PARTS], n_order = 0;
    uint32_t other_bytes = (lowest_addr < flash_bytes) ? lowest_addr : 0;
    for (size_t i = 0; i < n_parts; i++) {
        if (parts[i].size < 64 * 1024 && strcmp(parts[i].label, "nvs") != 0) other_bytes += parts[i].size;
        else order[n_order++] = i;
    }
    for (size_t i = 1; i < n_order; i++) {
        for (size_t j = i; j > 0; j--) {
            const esp_partition_t *x = &parts[order[j - 1]], *y = &parts[order[j]];
            int rx = x->type == ESP_PARTITION_TYPE_APP ? 0 : strcmp(x->label, "nvs") == 0 ? 2 : 1;
            int ry = y->type == ESP_PARTITION_TYPE_APP ? 0 : strcmp(y->label, "nvs") == 0 ? 2 : 1;
            bool swap = ry < rx ||
                        (ry == rx && (rx == 0 ? y->address < x->address : y->size > x->size));
            if (!swap) break;
            size_t t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
    }

    for (size_t oi = 0; oi < n_order; oi++) {
        const esp_partition_t *p = &parts[order[oi]];
        char pname[64];
        if (p->type == ESP_PARTITION_TYPE_APP) {
            snprintf(pname, sizeof(pname), "App code, %s%s", p->label,
                     (running && running->address == p->address) ? " (running)" : "");
        } else {
            snprintf(pname, sizeof(pname), "%s", partition_friendly_name(p->label));
        }
        bool have_used = false;
        uint64_t used = 0;

        if (strcmp(p->label, "storage") == 0) {
            used = storage_used_bytes_internal();
            have_used = true;
        } else if (strcmp(p->label, "bundled") == 0) {
            storage_entry_t *entries = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
            if (entries) {
                size_t n = storage_list_bundled(entries, STORAGE_LIST_MAX);
                for (size_t j = 0; j < n; j++) used += entries[j].size;
                free(entries);
                have_used = true;
            }
        } else if (strcmp(p->label, "nvs") == 0) {
            nvs_stats_t st;
            if (nvs_get_stats(NULL, &st) == ESP_OK && st.total_entries) {
                /* NVS entries are fixed 32-byte pages -- an approximation
                 * (a value can span several), but close enough to size this
                 * partition against, and the % used is exact either way. */
                used = (uint64_t)st.used_entries * 32;
                have_used = true;
            }
        } else if (p->type == ESP_PARTITION_TYPE_APP) {
            /* ota_0/ota_1: real on-flash image size (header + segments +
             * appended hash), not just "it's an app slot, who knows how
             * much of it is spoken for." esp_image_get_metadata() only
             * parses headers to add up segment lengths (do_verify=false,
             * skip_check_checksum=true internally) -- it does NOT hash or
             * verify the whole ~1.4MB image, so this is cheap enough to
             * call synchronously on every page load, unlike a full
             * esp_ota_*-style validation pass would be. A never-written
             * slot (blank/erased flash, e.g. ota_1 before its first OTA
             * push) fails header parsing here -- left as have_used=false,
             * which correctly falls through to the plain "capacity" row
             * below instead of claiming a false 0% used. */
            esp_partition_pos_t pos = { .offset = p->address, .size = p->size };
            esp_image_metadata_t meta;
            if (esp_image_get_metadata(&pos, &meta) == ESP_OK) {
                used = meta.image_len;
                have_used = true;
            }
        }

        char cs[16], us[16];
        unsigned pct = (p->size && have_used) ? (unsigned)(100ULL * used / p->size) : 0;
        if (have_used) {
            off = appendf(buf, cap, off,
                "<div class=\"statusrow indent\"><span class=\"label\">%s</span>"
                "<span>%s / %s (%u%%)</span></div>"
                "<div class=\"membar\"><div class=\"membarfill\" style=\"width:%u%%\"></div></div>",
                pname, fmt_bytes((size_t)used, us, sizeof(us)),
                fmt_bytes(p->size, cs, sizeof(cs)), pct, pct);
        } else {
            off = appendf(buf, cap, off,
                "<div class=\"statusrow indent\"><span class=\"label\">%s</span>"
                "<span>%s %s</span></div>",
                pname, fmt_bytes(p->size, cs, sizeof(cs)),
                i18n_str("memmap.capacity", "capacity"));
        }
    }

    if (other_bytes) {
        char os[16];
        off = appendf(buf, cap, off,
            "<div class=\"statusrow indent\"><span class=\"label\">%s</span>"
            "<span>%s</span></div>",
            i18n_str("memmap.other", "Other (bootloader, partition table, OTA data, radio calibration)"),
            fmt_bytes(other_bytes, os, sizeof(os)));
    }

    uint32_t unallocated = (flash_bytes > allocated) ? flash_bytes - allocated : 0;
    char us[16], fs[16];
    /* This hint's translated text still carries a %s (the allocated-bytes
     * figure) -- render into a scratch buffer first, same two-step pattern
     * used elsewhere in this file for the same reason. */
    char fit8mb_hint[500];
    snprintf(fit8mb_hint, sizeof(fit8mb_hint),
        (allocated <= 8u * 1024 * 1024)
            ? i18n_str("memmap.fits_8mb",
                       "%s of the flash is allocated, so this layout would also fit an 8 MB chip.")
            : i18n_str("memmap.no_fit_8mb",
                       "%s of the flash is allocated, so this layout needs the 16 MB chip."),
        fmt_bytes(allocated, fs, sizeof(fs)));
    off = appendf(buf, cap, off,
        "<div class=\"statusrow indent\"><span class=\"label\">%s</span>"
        "<span>%s %s</span></div>"
        "<p class=\"hint\">%s</p></div>",
        i18n_str("memmap.unallocated", "Unallocated"), fmt_bytes(unallocated, us, sizeof(us)),
        i18n_str("memmap.unallocated_hint", "free for future use (more/bigger partitions, ...)"),
        fit8mb_hint);

    return off;
}

/* The "line 2 or microSD" GPIO18-21 config card. */
static int append_hw_config_tab(char *buf, size_t cap, int off)
{

    board_hw_config_t cfg = board_hw_config_get();
    bool confirmed = board_hw_config_is_set();

    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"hwconfig\"><h2>%s</h2>"
        "<p class=\"hint\">%s: <b>%s</b>%s</p>",
        i18n_str("hwconfig.title", "Board hardware"),
        i18n_str("hwconfig.current", "Now"),
#if BOARD_LINE1_ON_EXPANDER
        cfg.num_lines > 1 ? i18n_str("hwconfig.2line_sd", "two phone lines + microSD card")
#else
        cfg.num_lines > 1 ? i18n_str("hwconfig.2line", "two phone lines")
#endif
                           : (cfg.has_microsd ? i18n_str("hwconfig.1line_sd", "one phone line + microSD card")
                                               : i18n_str("hwconfig.1line_nosd", "one phone line + pin outputs")),
        confirmed ? "" : i18n_str("hwconfig.unconfirmed",
                                  " — <strong>unconfirmed default, please check below</strong>"));

    if (!confirmed) {
        board_hw_evidence_t ev = board_hw_detect_evidence();
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">%s</span>"
            "<span>%s</span></div>",
            i18n_str("hwconfig.card_detect", "microSD card detect"),
            ev.card_present ? i18n_str("hwconfig.card_present", "card physically present")
                            : i18n_str("hwconfig.card_absent", "no card detected"));
        if (ev.valid) {
            off = appendf(buf, cap, off,
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span>%s</span></div>",
                i18n_str("hwconfig.evidence", "Advisory evidence"),
                ev.looks_like_line2
                    ? i18n_str("hwconfig.evidence_line2", "looks more like a populated line 2")
                    : i18n_str("hwconfig.evidence_no_line2",
                               "looks more like an unpopulated line 2 (no SD hardware would "
                               "explain this either)"));
        }
    }

    /* Two orthogonal selects rather than one flattened variant list: what
     * GPIO18-21 are wired to (line 2 XOR microSD -- a real either/or) and
     * whether a BM64 companion is fitted, which is independent of both. The
     * old single dropdown would have needed an entry per combination, and
     * the board generation isn't in here at all because it's a compile-time
     * choice (CONFIG_BOARD_TYPE_*) -- it's shown above and confirmed
     * separately, not selected. */
#if BOARD_LINE1_ON_EXPANDER
    /* No J5 and nothing to choose on GPIO18-21: the microSD card always works. */
    const char *pins_option = "";
    const char *variant_label = i18n_str("hwconfig.variant_label_v6", "Phone lines");
    const char *opt_2line = i18n_str("hwconfig.opt_2line_v6", "Two phone lines + microSD card");
    const char *opt_1line = i18n_str("hwconfig.opt_1line_v6", "One phone line + microSD card");
    const char *variant_hint = i18n_str("hwconfig.hint_v6",
        "The second line's AG1171 runs from an I/O expander on this board, so the microSD card "
        "works either way. Choosing a Bluetooth module turns Bluetooth on; None turns it off. "
        "Firmware can't see what's fitted, so a wrong answer here drives real hardware as the "
        "wrong thing");
#else
    const char *pins_option = i18n_str("hwconfig.opt_pins", "Pin outputs (one phone line, no microSD)");
    const char *variant_label = i18n_str("hwconfig.variant_label", "J5 (GPIO18-21) is used for");
    const char *opt_2line = i18n_str("hwconfig.opt_2line", "A second phone line");
    const char *opt_1line = i18n_str("hwconfig.opt_1line_sd", "A microSD card (one phone line)");
    const char *variant_hint = i18n_str("hwconfig.hint",
                 "J5 carries one of three things: a <b>second phone line</b> (J5 shunts on, "
                 "second AG1171 fitted), the <b>microSD card</b> (shunts off), or four "
                 "<b>pin outputs</b> for dial codes (shunts off, no card; set them up on Dial "
                 "Codes). Choosing a Bluetooth module turns Bluetooth on; None turns it off. "
                 "Firmware can't see what's fitted, so a wrong answer here drives real "
                 "hardware as the wrong thing");
#endif
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/board_hw_set\" class=\"settings-form\">"
        "<label>%s"
        "<select name=\"lines\">"
        "<option value=\"2line\"%s>%s</option>"
        "<option value=\"1line_sd\"%s>%s</option>"
        "%s%s%s%s%s"
        "</select></label>"
        "<label>%s"
        "<select name=\"bt\">"
        "<option value=\"none\"%s>%s</option>"
        "<option value=\"auto\"%s>%s</option>"
        "<option value=\"bm64\"%s>%s</option>"
        "<option value=\"bt401\"%s>%s</option>"
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\">%s</button>"
        "<button type=\"submit\" name=\"reboot\" value=\"1\" class=\"primary\">%s</button></div>"
        "</form>"
        "<p class=\"hint\">%s %s</p>",
        variant_label,
        cfg.num_lines > 1 ? " selected" : "",
        opt_2line,
        (cfg.num_lines == 1 && (cfg.has_microsd || !pins_option[0])) ? " selected" : "",
        opt_1line,
        pins_option[0] ? "<option value=\"1line_nosd\"" : "",
        (pins_option[0] && cfg.num_lines == 1 && !cfg.has_microsd) ? " selected" : "",
        pins_option[0] ? ">" : "",
        pins_option,
        pins_option[0] ? "</option>" : "",
        i18n_str("hwconfig.bt_label", "Bluetooth module"),
        cfg.bt_module == BOARD_BT_NONE && !cfg.bt_autodetect ? " selected" : "",
        i18n_str("hwconfig.bt_no", "None"),
        cfg.bt_module == BOARD_BT_NONE && cfg.bt_autodetect ? " selected" : "",
        i18n_str("hwconfig.bt_auto", "Look for one at boot"),
        cfg.bt_module == BOARD_BT_BM64 ? " selected" : "",
        i18n_str("hwconfig.bt_yes", "BM64 module fitted"),
        cfg.bt_module == BOARD_BT_BT401 ? " selected" : "",
        i18n_str("hwconfig.bt_bt401", "BT401 module fitted"),
        i18n_str("hwconfig.button", "Save (takes effect on reboot)"),
        i18n_str("hwconfig.button_reboot", "Save and reboot"),
        variant_hint,
        confirmed
            ? i18n_str("hwconfig.hint_confirmed", "— please double-check before changing it")
            : i18n_str("hwconfig.hint_unconfirmed",
                       "— the setting above was pre-filled from onboard evidence and should "
                       "already work, but please confirm it matches what you actually built"));
    off = append_hint(buf, cap, off,
        i18n_str("hwconfig.bt_hint_lead",
                 "Choose the Bluetooth module that's fitted; that turns Bluetooth on (its "
                 "settings are on the Bluetooth tab)."),
        i18n_str("hwconfig.bt_hint_detail",
                 "The companion's audio is always line 1 and its UART is always GPIO16/17, so "
                 "it works alongside either choice above. On SMD4 its control pins share line "
                 "1's (GPIO18-20), so on a 2-line board pull J5's four shunts, wire the module "
                 "to J5, and choose \"Pin outputs\" above — line 2 stays stuffed but disconnected."));
    off = appendf(buf, cap, off, "</div>");

    return off;
}

/* Diagnostics tab: runtime log level (and, in test builds, test-mode
 * controls -- see Phase 2). */
/* Guided hardware bring-up check (selftest.h). Structured around the lesson
 * from 2026-09-26: the hook path and the audio path fail independently, so
 * each line gets one check for each, and a pass on one says nothing about the
 * other. Three step kinds render differently -- automatic ones are already
 * judged, ACTION steps ask the operator to do something physical and have
 * firmware verify it, CONFIRM steps can only be judged by ear. */
/* The audio-level check's full measurement, collapsed under its row: one line
 * per level tried (highest first), so a distortion problem can be located
 * instead of just being told "failed". */
static int append_level_report(char *buf, size_t cap, int off, int line)
{
    const selftest_level_report_t *r = selftest_level_report(line);
    if (!r || !r->valid || r->n == 0) return off;
    if (r->recommended && r->recommended < r->saved_level)
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/speaker_volume\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<input type=\"hidden\" name=\"vol\" value=\"%u\">"
            "<button type=\"submit\">Set line %d to level %u</button></form>",
            line, r->recommended, line + 1, r->recommended);
    off = appendf(buf, cap, off,
        "<details class=\"hint-detail\"><summary></summary>"
        "<table class=\"mini\"><thead><tr><th>Level</th><th>dB</th><th>Tone</th><th>Peak</th>"
        "<th>Distortion</th><th>Worst product</th></tr></thead><tbody>");
    /* Highest level first. */
    bool done[SELFTEST_LEVEL_MAX_POINTS] = {0};
    for (int shown = 0; shown < r->n; shown++) {
        int best = -1;
        for (int i = 0; i < r->n; i++)
            if (!done[i] && (best < 0 || r->pt[i].level > r->pt[best].level)) best = i;
        done[best] = true;
        const selftest_level_point_t *p = &r->pt[best];
        bool clean = p->distortion_pct < 5.0f;
        off = appendf(buf, cap, off,
            "<tr><td>%u%s</td><td>%.1f</td><td>%.1f dBFS</td><td>%.1f dBFS</td>"
            "<td><span class=\"pill %s\">%.1f%%</span>%s</td><td>%.0f Hz, %.1f dBFS</td></tr>",
            p->level, p->level == r->saved_level ? " &larr; current" : "",
            (p->level - 30) * 1.5, p->tone_dbfs, p->peak_dbfs,
            clean ? "on" : "off", p->distortion_pct,
            p->clipped ? " (clipped)" : "", p->worst_hz, p->worst_dbfs);
    }
    off = appendf(buf, cap, off,
        "</tbody></table><p class=\"hint\">Each row is one half-second test tone (350 + 450 Hz) "
        "played at that earpiece level and measured as it comes back from the phone-line chip. "
        "Tone and peak are at the codec's input; they fall 1.5 dB per level, as they should. "
        "Distortion is the energy at the other frequencies a squashed signal creates "
        "(difference and sum tones, harmonics, intermodulation) relative to the two tones; "
        "under 5%% is acceptable, and the worst product shows where it is. A row that distorts "
        "while lower ones don't means that level overdrives something after the codec. The "
        "same steps stream to the serial monitor, and the console command "
        "<code>tonetest %d</code> repeats one measurement.</p></details>", line);
    return off;
}

static int append_selftest_card(char *buf, size_t cap, int off)
{
    const selftest_report_t *rep = selftest_report();
    char board_id[16] = {0};
    selftest_board_id(board_id, sizeof(board_id));

    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<p class=\"hint\">%s</p>"
        "<form method=\"POST\" action=\"/selftest_begin\" class=\"settings-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>",
        i18n_str("diag.selftest.title", "Hardware bring-up check"),
        i18n_str("diag.selftest.board_id", "Board ID"), board_id,
        i18n_str("diag.selftest.hint",
                 "Checks a newly built board one part at a time, and keeps the results so a "
                 "later failure can be compared with a run that passed."),
        i18n_str("diag.selftest.start", "Run automatic checks"));

    if (selftest_busy()) {
        off = appendf(buf, cap, off,
            "<p class=\"hint-lead\">%s</p>"
            "<script>setTimeout(function(){location.reload();},1500);</script>",
            i18n_str("diag.selftest.busy",
                     "Step in progress — this page refreshes on its own until it finishes."));
    }

    if (rep->n > 0) {
        off = appendf(buf, cap, off,
            "<table class=\"filetable\"><thead><tr><th>%s</th><th>%s</th><th>%s</th></tr>"
            "</thead><tbody>",
            i18n_str("diag.selftest.col_check", "Check"),
            i18n_str("diag.selftest.col_result", "Result"),
            i18n_str("diag.selftest.col_what", "Detail / what to do"));

        for (int i = 0; i < rep->n; i++) {
            const selftest_check_t *c = &rep->checks[i];
            const char *badge, *label;
            switch (c->result) {
                case SELFTEST_PASS: badge = "on";  label = i18n_str("diag.selftest.pass", "pass"); break;
                case SELFTEST_FAIL: badge = "off"; label = i18n_str("diag.selftest.fail", "FAIL"); break;
                case SELFTEST_SKIP: badge = "";    label = i18n_str("diag.selftest.skip", "n/a"); break;
                default:            badge = "warn"; label = i18n_str("diag.selftest.todo", "to do"); break;
            }
            char detail[SELFTEST_DETAIL_MAX * 2];
            html_escape(c->detail[0] ? c->detail : (c->instruction ? c->instruction : ""),
                        detail, sizeof(detail));

            off = appendf(buf, cap, off,
                "<tr><td>%s</td><td><span class=\"pill %s\">%s</span></td><td>%s",
                c->title, badge, label, detail);

            /* The audio-level check stays re-runnable after it has a result:
             * it's a measurement, not a one-time human gesture. */
            bool is_level = strncmp(c->id, "level", 5) == 0, is_echo = strncmp(c->id, "echo", 4) == 0;
            if ((is_level || is_echo) && c->result != SELFTEST_SKIP && !selftest_busy()) {
                off = appendf(buf, cap, off,
                    "<form method=\"POST\" action=\"/selftest_action\" class=\"settings-form\">"
                    "<input type=\"hidden\" name=\"id\" value=\"%s\">"
                    "<div class=\"toolbar sub\"><button type=\"submit\">%s</button></div></form>",
                    c->id, c->result == SELFTEST_PENDING && !c->detail[0]
                        ? i18n_str("diag.selftest.measure", "Measure (about 10 s)")
                        : i18n_str("diag.selftest.measure_again", "Measure again"));
                if (is_level) off = append_level_report(buf, cap, off, c->id[strlen(c->id) - 1] == '1' ? 1 : 0);
            } else if (c->result == SELFTEST_PENDING && c->kind == SELFTEST_ACTION &&
                       !is_level && !is_echo) {
                off = appendf(buf, cap, off,
                    "<form method=\"POST\" action=\"/selftest_action\" class=\"settings-form\">"
                    "<input type=\"hidden\" name=\"id\" value=\"%s\">"
                    "<div class=\"toolbar sub\"><button type=\"submit\">%s</button></div></form>",
                    c->id, i18n_str("diag.selftest.watch", "Watch for it now (15s)"));
            } else if (c->result == SELFTEST_PENDING && c->kind == SELFTEST_CONFIRM) {
                if (strncmp(c->id, "ring", 4) == 0) {
                    off = appendf(buf, cap, off,
                        "<form method=\"POST\" action=\"/selftest_stimulus\" class=\"settings-form\">"
                        "<input type=\"hidden\" name=\"id\" value=\"%s\">"
                        "<div class=\"toolbar sub\"><button type=\"submit\">%s</button></div></form>",
                        c->id, i18n_str("diag.selftest.ring_now", "Ring it now"));
                }
                off = appendf(buf, cap, off,
                    "<form method=\"POST\" action=\"/selftest_answer\" class=\"settings-form\">"
                    "<input type=\"hidden\" name=\"id\" value=\"%s\">"
                    "<div class=\"toolbar sub\">"
                    "<button type=\"submit\" name=\"ok\" value=\"1\">%s</button> "
                    "<button type=\"submit\" name=\"ok\" value=\"0\">%s</button>"
                    "</div></form>",
                    c->id, i18n_str("diag.selftest.yes", "Yes"),
                    i18n_str("diag.selftest.no", "No"));
            }
            off = appendf(buf, cap, off, "</td></tr>");
        }
        off = appendf(buf, cap, off,
            "</tbody></table>"
            "<form method=\"POST\" action=\"/selftest_save\" class=\"settings-form\">"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form>",
            i18n_str("diag.selftest.save", "Record this run on the board"));
    }

    /* Prior runs: the whole reason results live on the board rather than on
     * whoever ran the test -- "did this ever pass?" months later. */
    selftest_run_t hist[SELFTEST_HISTORY_MAX];
    size_t n_hist = selftest_history_get(hist, SELFTEST_HISTORY_MAX);
    if (n_hist > 0) {
        off = appendf(buf, cap, off,
            "<h3>%s</h3><table class=\"filetable\"><thead><tr><th>%s</th><th>%s</th></tr>"
            "</thead><tbody>",
            i18n_str("diag.selftest.history", "Previous runs"),
            i18n_str("diag.selftest.when", "When"),
            i18n_str("diag.selftest.outcome", "Outcome"));
        for (size_t i = 0; i < n_hist; i++) {
            char when[40];
            if (hist[i].unix_time) {
                time_t t = (time_t)hist[i].unix_time;
                struct tm tmv;
                localtime_r(&t, &tmv);
                strftime(when, sizeof(when), "%Y-%m-%d %H:%M %Z", &tmv);
            } else {
                snprintf(when, sizeof(when), "%s",
                         i18n_str("diag.selftest.no_clock", "date unknown (clock unsynced)"));
            }
            off = appendf(buf, cap, off,
                "<tr><td>%s</td><td>%u pass, %u fail, %u n/a, %u unanswered</td></tr>",
                when, hist[i].n_pass, hist[i].n_fail, hist[i].n_skip, hist[i].n_pending);
        }
        off = appendf(buf, cap, off, "</tbody></table>");
    }

    off = appendf(buf, cap, off, "</div>");
    return off;
}

/* "How do I reflash this board" tile: the exact commands for THIS board's type
 * and flash size (the same build-folder rules as bringup/flash_board.py), so
 * nobody has to remember that an SMD2 and an 8 MB SMD4 each have their own
 * build directory and sdkconfig. */
static int append_flash_help_card(char *buf, size_t cap, int off)
{
    const char *pcb = board_pcb_variant_name();
    const char *key = BOARD_IMAGE_TYPE;
    uint32_t flash_bytes = 0;
    esp_flash_get_size(NULL, &flash_bytes);
    bool mb8 = flash_bytes && flash_bytes <= 8u * 1024 * 1024;
    char bdir[40];
    if (!strcmp(key, "smd4") && !mb8) snprintf(bdir, sizeof(bdir), "build");
    else snprintf(bdir, sizeof(bdir), "build.%s%s", key, mb8 ? "_8mb" : "");
    bool dflt = !strcmp(bdir, "build");

    char manual[200], mon[200];
    if (dflt) {
        snprintf(manual, sizeof(manual), "idf.py -p PORT flash monitor");
        snprintf(mon, sizeof(mon), "idf.py -p PORT monitor");
    } else {
        snprintf(manual, sizeof(manual),
                 "idf.py -B %s -D SDKCONFIG=%s/sdkconfig -p PORT flash monitor", bdir, bdir);
        snprintf(mon, sizeof(mon), "idf.py -B %s -D SDKCONFIG=%s/sdkconfig -p PORT monitor", bdir, bdir);
    }

    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>%s</h2>"
        "<p class=\"hint-lead\">%s <b>%s</b>, %u MB flash.</p>"
        "<script>function copyCmd(b){var t=b.parentNode.querySelector('pre').innerText;"
        "function fb(){var a=document.createElement('textarea');a.value=t;a.style.position='fixed';"
        "a.style.opacity='0';document.body.appendChild(a);a.select();"
        "try{document.execCommand('copy');}catch(e){}document.body.removeChild(a);}"
        "if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(t).catch(fb);}"
        "else{fb();}var o=b.textContent;b.textContent='Copied!';"
        "setTimeout(function(){b.textContent=o;},1500);}</script>"
        "<h3>%s</h3><div><pre class=\"cmd\">cd firmware\n. ~/esp/esp-idf/export.sh\n"
        "./bringup/flash_board.py --board %s</pre>"
        "<button type=\"button\" onclick=\"copyCmd(this)\">Copy</button></div>"
        "<h3>%s</h3><div><pre class=\"cmd\">cd firmware\n. ~/esp/esp-idf/export.sh\n%s</pre>"
        "<button type=\"button\" onclick=\"copyCmd(this)\">Copy</button></div>"
        "<h3>%s</h3><div><pre class=\"cmd\">cd firmware\n. ~/esp/esp-idf/export.sh\n%s</pre>"
        "<button type=\"button\" onclick=\"copyCmd(this)\">Copy</button></div>",
        i18n_str("flashhelp.title", "Flashing and serial monitor"),
        i18n_str("flashhelp.lead", "Commands for this board:"), pcb,
        (unsigned)(flash_bytes >> 20),
        i18n_str("flashhelp.easy", "Easiest: build, flash and check in one step"), key,
        i18n_str("flashhelp.manual", "Or by hand"), manual,
        i18n_str("flashhelp.monitor", "Just the serial log, without flashing"), mon);
    off = append_hint(buf, cap, off,
        i18n_str("flashhelp.hint_lead",
                 "Replace PORT with the board's serial port. Press Ctrl+] to leave the monitor."),
        i18n_str("flashhelp.hint_detail",
                 "PORT is <code>/dev/cu.usbmodem*</code> on a Mac, <code>/dev/ttyACM0</code> on "
                 "Linux, <code>COM3</code> or similar on Windows (the board's USB-C, which is "
                 "the chip's own USB port). Run <code>./bringup/flash_board.py</code> first to "
                 "see the port it finds. The first flash of a new board type creates its build "
                 "folder, which takes a few minutes. Only one program can use the serial port at a "
                 "time: close any other monitor (or a flash in progress) before starting one. "
                 "If the monitor shows nothing, press RESET; "
                 "a board left idle for several minutes can be asleep. A board stuck in download "
                 "mode needs a USB unplug and replug. To update over Wi-Fi instead, upload "
                 "<code>build/rotary_phone_gateway.bin</code> under Settings &rarr; Hardware "
                 "&rarr; Firmware (best for a board that is already working; flash by USB while "
                 "you're testing a build, because a build that doesn't boot rolls back to the "
                 "old image)."));
    off = appendf(buf, cap, off, "</div>");
    return off;
}

/* Live levels through the voice effects, so "too loud" / "distorted" can be
 * read off instead of guessed. Polls /api/voice_fx once a second. */
static int append_fx_diag_card(char *buf, size_t cap, int off)
{
    int lines = board_hw_config_get().num_lines;
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>" LIVE_BOX("fx", "Update automatically"), i18n_str("fxdiag.title", "Voice effects: live levels"));
    off = append_hint(buf, cap, off,
        i18n_str("fxdiag.hint_lead",
                 "Pick an effect, then talk or call. The numbers show how loud the voice is going "
                 "into the effect and coming out, in dBFS (0 is the loudest the audio can be)."),
        i18n_str("fxdiag.hint_detail",
                 "<b>Hears</b> is what that line's earpiece gets from the other end; <b>sends</b> is "
                 "what goes out to a VoIP peer. Peak is the loudest instant and rms the average "
                 "loudness; a healthy effect comes out within about 2 dB of the rms going in, with "
                 "peaks well under -3 dBFS. <b>Limited</b> counts samples the peak limiter had to "
                 "bend; a few are normal on loud peaks, a steady stream means the level going in "
                 "is too hot. To hear your own voice through an effect with no call, set it here "
                 "and use the console: <code>loopback 0 1</code>, lift the handset and talk "
                 "(<code>fx</code> and <code>fxstat</code> do the same from the console). An "
                 "effect set here ends when the line hangs up."));
    for (int l = 0; l < lines; l++) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Line %d</span><span>"
            "<select id=\"fxsel%d\" onchange=\"fxSet(%d,this.value)\">"
            "<option value=\"0\">off</option><option value=\"1\">1 Dalek</option>"
            "<option value=\"2\">2 chipmunk</option><option value=\"5\">5 robot</option>"
            "<option value=\"6\">6 tremolo</option>"
            "</select></span></div>"
            "<pre class=\"cmd\" id=\"fxout%d\">waiting for audio...</pre>", l + 1, l, l, l);
    }
    off = appendf(buf, cap, off,
        "<script>"
        "function fxSet(l,v){fetch('/voice_fx_test',{method:'POST',headers:"
        "{'Content-Type':'application/x-www-form-urlencoded'},body:'line='+l+'&fx='+v});}"
        "function fxLine(n,s){return n?(' in '+s.in_pk.toFixed(1)+' pk / '+s.in_rms.toFixed(1)+' rms'"
        "+'  ->  out '+s.out_pk.toFixed(1)+' pk / '+s.out_rms.toFixed(1)+' rms   limited '+s.lim):' idle';}"
        "function fxPoll(f){if((!f&&(document.hidden||!fxOn()))||fxPoll.b)return;fxPoll.b=1;fetch('/api/voice_fx').then(function(r){return r.json();}).then(function(d){"
        "d.forEach(function(x){var sel=document.getElementById('fxsel'+x.line);"
        "if(sel&&document.activeElement!==sel)sel.value=x.fx;"
        "document.getElementById('fxout'+x.line).textContent="
        "(x.fx?x.name:'no effect active')+'\\n  hears:'+fxLine(x.down.n,x.down)+'\\n  sends:'+fxLine(x.up.n,x.up);});"
        "}).catch(function(){}).then(function(){fxPoll.b=0;});}"
        "var fxOn=arLiveBox('fx',fxPoll);fxPoll(1);setInterval(function(){fxPoll();},2000);"
        "</script></div>");
    return off;
}

/* Diagnostics: record the next call, both directions, to the microSD card
 * (callcap.h). One-shot: arm it, lift the handset, hang up. */
static int append_callcap_card(char *buf, size_t cap, int off)
{
    callcap_state_t st = callcap_state();
    bool sd = storage_using_sd();
    unsigned local_secs = sd ? 0 : callcap_local_secs_free();
    char status[256], last[STORAGE_MAX_NAME * 6] = "", last_u[STORAGE_MAX_NAME * 3] = "";
    switch (st) {
        case CALLCAP_ARMED:     snprintf(status, sizeof(status), "armed: lift a handset to start"); break;
        case CALLCAP_RECORDING: snprintf(status, sizeof(status), "recording, %u s", callcap_elapsed_secs()); break;
        case CALLCAP_SAVING:    snprintf(status, sizeof(status), "saving..."); break;
        default:
            if (sd) snprintf(status, sizeof(status), "off (records to the microSD card)");
            else if (local_secs < 20)
                snprintf(status, sizeof(status),
                         "off (internal flash is full: free some space under Storage, or fit a "
                         "<a href=\"/settings?tab=hardware#hwconfig\">microSD card</a>)");
            else snprintf(status, sizeof(status),
                          "off (records to internal flash: room for about %u:%02u; a "
                          "<a href=\"/settings?tab=hardware#hwconfig\">microSD card</a> holds 20 minutes)",
                          local_secs / 60, local_secs % 60);
    }
    if (callcap_last_name()[0]) {
        html_escape(callcap_last_name(), last, sizeof(last));
        url_encode_path(callcap_last_name(), last_u, sizeof(last_u));
    }
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Call recording</h2>" LIVE_BOX("cap", "Reload when a recording finishes")
        "<div class=\"statusrow\"><span class=\"label\">Status</span><span>%s</span></div>",
        status);
    if (last[0]) {
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Last recording</span>"
            "<span><a href=\"/media/%s\">%s</a> (%u s%s)</span></div>",
            last_u, last, callcap_last_secs(),
            callcap_last_dropped_ms() ? ", some audio lost to slow writes" : "");
    }
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/callcap_%s\" class=\"settings-form\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\"%s>%s</button></div></form>",
        st == CALLCAP_IDLE ? "arm" : "cancel", (st == CALLCAP_IDLE && !sd && local_secs < 20) ? " disabled" : "",
        st == CALLCAP_IDLE ? "Record the next call"
                           : st == CALLCAP_ARMED ? "Cancel" : "Stop and save");
    off = append_hint(buf, cap, off,
        "Records everything on the line for the next call, from the moment you pick up until you hang "
        "up, and switches itself off again. Left channel: what the phone sends (your voice, touch-tone "
        "dialing). Right channel: what the earpiece hears (dial tone, ringback, clips, the other "
        "person). For demos and bug reports.",
        "Saved as \"call record YYMMDD HHMMSS.wav\" (listed under Storage). To a microSD card: 16 kHz "
        "stereo, about 4 MB a minute, 20 minutes at most. With no card: to internal flash, 8 kHz stereo "
        "(the phone line carries nothing above 3.4 kHz), using only its free space so no messages are "
        "deleted for it; it stops when that's full. Internal flash doesn't clear these out by itself: "
        "delete them when you're done. On a two-line call, either line's recording has both voices. The "
        "bell ringing isn't on the line as sound (the board makes ring voltage), and rotary dial clicks "
        "may not show: pick those up with a microphone. Needs about 50 KB of free memory.");
    /* The status above is rendered once: reload when a call starts, ends or a
     * recording is saved, so the new file shows without a manual refresh.
     * Recording names are generated ("call record YYMMDD HHMMSS.wav"), so
     * they're safe inside a JS string. */
    static const char *const cs[] = { "idle", "armed", "recording", "saving" };
    return appendf(buf, cap, off,
        "<script>(function(){var st='%s',last='%s';var capOn=arLiveBox('cap',function(){});"
        "var cb=0;setInterval(function(){if(cb||document.hidden||!capOn())return;cb=1;"
        "fetch('/api/status').then(function(r){return r.json();}).then(function(j){"
        "if(j.callcap!==st||(j.callcap_last||'')!==last)location.reload();"
        "}).catch(function(){}).then(function(){cb=0;});},3000);})();</script></div>",
        cs[st & 3], callcap_last_name());
}

/* Diagnostics: a line's call audio, live, for OBS (livestream.h). The link
 * carries the key, so only a signed-in viewer sees it. */
static int append_livestream_card(char *buf, size_t cap, int off)
{
    bool on = livestream_enabled();
    livestream_status_t st = livestream_status();
    char status[160];
    if (!on) snprintf(status, sizeof(status), "off");
    else if (st.streaming)
    {
        char lost[48] = "";
        if (st.dropped_ms) snprintf(lost, sizeof(lost), ", %lu ms of audio lost", (unsigned long)st.dropped_ms);
        snprintf(status, sizeof(status), "streaming line %d (%s) to %s for %lu:%02lu%s", st.line + 1,
                 st.stereo ? "stereo" : "mono", st.client, (unsigned long)(st.secs / 60),
                 (unsigned long)(st.secs % 60), lost);
    }
    else if (board_hw_config_get().num_lines > 1) snprintf(status, sizeof(status), "on for line %d, waiting for a listener", livestream_line() + 1);
    else snprintf(status, sizeof(status), "on, waiting for a listener");
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"livestream\"><h2>Live call audio</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Status</span><span>%s</span></div>", status);
    if (!s_viewer_signed_in) {
        return appendf(buf, cap, off, "<p class=\"muted\">Sign in to turn it on or see its link.</p></div>");
    }
    if (on) {
        char ip[16], key[LIVESTREAM_KEY_LEN + 1];
        wifi_get_ip_str(ip, sizeof(ip));
        livestream_key(key, sizeof(key));
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Link</span>"
            "<input type=\"text\" readonly onclick=\"this.select()\" style=\"flex:1;min-width:0\" "
            "value=\"http://%s:%d/live.wav?key=%s\"></div>", ip, LIVESTREAM_PORT, key);
    }
    bool multi = board_hw_config_get().num_lines > 1;
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/livestream\" class=\"settings-form\"><div class=\"toolbar sub\">");
    if (on) {
        off = appendf(buf, cap, off,
            "<button type=\"submit\" name=\"action\" value=\"off\" class=\"primary\">Turn off</button>"
            "<button type=\"submit\" name=\"action\" value=\"newkey\">New link</button>");
    } else if (multi) {
        off = appendf(buf, cap, off,
            "<button type=\"submit\" name=\"action\" value=\"on0\" class=\"primary\">Turn on for line 1</button>"
            "<button type=\"submit\" name=\"action\" value=\"on1\" class=\"primary\">Turn on for line 2</button>");
    } else {
        off = appendf(buf, cap, off,
            "<button type=\"submit\" name=\"action\" value=\"on\" class=\"primary\">Turn on</button>");
    }
    off = appendf(buf, cap, off, "</div></form>");
    off = append_hint(buf, cap, off,
        "Sends a line's audio, live, to OBS or another player on your network: both sides of the call, mixed.",
        "In OBS, add a Media Source, untick \"Local File\", paste the link into Input, and tick \"Restart "
        "playback when source becomes active\". The board sends it about 0.1 s behind; to keep OBS "
        "from adding more, set the source's Network Buffering to 0 MB, then line up what's left with "
        "the Sync Offset in OBS's Advanced Audio Properties. "
        "16 kHz, 16-bit mono WAV, silence between calls. Add <code>&amp;stereo=1</code> for the two "
        "sides on separate channels (left: what the phone sends; right: what the earpiece hears), as "
        "in a call recording. One listener at a time, and one line at a time (choose it above; the board's "
        "memory can't carry two streams): to stream the other line, turn this off and turn it on for that "
        "line, which frees the memory in between. A new listener replaces the old. It turns itself off "
        "after an hour with no player connected. Anyone with the link "
        "can listen while it's on, so it's off after a restart, and New link stops the old one working. "
        "While a call recording is running on the same line, the stream is silent. Also works in VLC "
        "(Open Network) and with <code>ffplay</code>.");
    return appendf(buf, cap, off, "</div>");
}

/* Wraps each card on the Diagnostics tab as a <details> with the h2 as its summary, always open and
 * not collapsible (the layout is the folding one's, minus the folding). Cards keep their live
 * scripts: the nodes are moved, not rebuilt. */
static const char DIAG_FOLD_JS[] =
    "<script>(function(){"
    "document.querySelectorAll('.cards > .card,.cards > .diagrow > .card').forEach(function(c){var h=c.firstElementChild;"
    "if(!h||h.tagName!=='H2')return;var d=document.createElement('details'),s=document.createElement('summary');"
    "d.className=c.className+' dg';if(c.id)d.id=c.id;s.appendChild(h);d.appendChild(s);"
    "while(c.firstChild)d.appendChild(c.firstChild);d.open=true;"
    "s.addEventListener('click',function(e){e.preventDefault();});"
    "d.addEventListener('toggle',function(){d.open=true;});c.parentNode.replaceChild(d,c);});"
    "})();</script>";

/* Diagnostics: how the last (or current) VoIP/board-to-board call sounded on
 * the wire, from rtp.c's counters. Always collected (a few integer adds per
 * 20 ms packet); this card just reads them. What it counts is what THIS board
 * received, so for a two-board call open the other board's page too. */
static int append_call_quality_card(char *buf, size_t cap, int off)
{
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Call diagnostics</h2>"
        "<p class=\"hint\">How the last call arrived at this board, counted from the audio "
        "packets (20 ms each). Reload the page after a call. Only calls over the network "
        "(board to board or VoIP) are counted.</p>");
    int n = board_hw_config_get().num_lines;
    for (int l = 0; l < n; l++) {
        rtp_stats_t t;
        rtp_stats_get(l, &t);
        off = appendf(buf, cap, off, "<h3>Line %d%s</h3>", l + 1, t.active ? " (call in progress)" : "");
        if (t.rx_pkts == 0 && t.tx_pkts == 0) {
            off = appendf(buf, cap, off, "<p class=\"hint\">No network call since this board started.</p>");
            continue;
        }
        uint32_t expected = t.rx_pkts + t.rx_lost;
        unsigned loss_x10 = expected ? (unsigned)((uint64_t)t.rx_lost * 1000 / expected) : 0;
        const char *loss_cls = loss_x10 >= 50 ? "bad" : loss_x10 >= 10 ? "busy" : "on";
        const char *gap_cls = t.rx_max_gap_ms >= 150 ? "bad" : t.rx_max_gap_ms >= 60 ? "busy" : "on";
        off = appendf(buf, cap, off,
            "<div class=\"statusrow\"><span class=\"label\">Call length</span><span>%lu s</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Packets received</span><span>%lu</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Packets lost</span>"
            "<span><span class=\"pill %s\">%lu (%u.%u%%)</span></span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Out of order / too late to play</span><span>%lu / %lu</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Jitter (timing wobble)</span><span>%lu.%lu ms</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Longest silence between packets</span>"
            "<span><span class=\"pill %s\">%lu ms</span></span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Gaps over 60 ms</span><span>%lu</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Playback buffer overflows</span><span>%lu</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Audio made up for lost packets</span><span>%lu ms</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Playout delay, last / most</span><span>%u / %u ms</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Sent / microphone underruns / send failures</span>"
            "<span>%lu / %lu / %lu</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Wi-Fi signal, start &rarr; end</span><span>%d &rarr; %d dBm</span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Lowest free memory since boot</span><span>%lu bytes</span></div>",
            (unsigned long)t.duration_s, (unsigned long)t.rx_pkts, loss_cls, (unsigned long)t.rx_lost,
            loss_x10 / 10, loss_x10 % 10, (unsigned long)t.rx_late, (unsigned long)t.too_late,
            (unsigned long)(t.jitter_us / 1000), (unsigned long)((t.jitter_us % 1000) / 100),
            gap_cls, (unsigned long)t.rx_max_gap_ms, (unsigned long)t.rx_gaps60,
            (unsigned long)t.dl_drops, (unsigned long)t.concealed_ms, t.jb_delay_ms, t.jb_max_delay_ms,
            (unsigned long)t.tx_pkts, (unsigned long)t.tx_underruns,
            (unsigned long)t.tx_send_fail, t.rssi_start, t.rssi_end, (unsigned long)t.heap_min_free);

        /* In plain words: the most likely cause first. */
        const char *verdict;
        if (t.tx_send_fail > 0)
            verdict = "This board could not send some packets: the Wi-Fi link or free memory is the problem here.";
        else if (loss_x10 >= 10 || t.rx_gaps60 > 5 || t.rx_late > 5)
            verdict = "Packets are being lost or arriving late on the way to this board: a weak or busy "
                      "Wi-Fi link (check the signal on both boards), or the other board turning Wi-Fi "
                      "power-save on. Broken-up audio is expected; the jitter buffer below can smooth it out.";
        else if (t.dl_drops > 0)
            verdict = "The network was fine, but this board's playback buffer overflowed: it is too busy "
                      "to play the audio in time (check the memory figure and what else is running).";
        else if (t.tx_underruns > 5)
            verdict = "The microphone side could not keep up, so the other end gets gaps: this board is too busy.";
        else if (t.rssi_end != 0 && t.rssi_end < -70)
            verdict = "The packets came through, but the Wi-Fi signal is weak (below -70 dBm) and may "
                      "drop out. Move the board or the router closer.";
        else
            verdict = "Nothing wrong seen on this side. If the call still sounded bad, check the other "
                      "board's numbers (this card only counts what this board received).";
        off = appendf(buf, cap, off, "<p class=\"hint\"><b>Reading:</b> %s</p>", verdict);
        if (t.jb_on)
            off = appendf(buf, cap, off,
                "<div class=\"statusrow\"><span class=\"label\">Jitter buffer: delay (most) / "
                "audio filled in / frames dropped to catch up / packets too late</span>"
                "<span>%u ms (%u) / %lu ms / %lu / %lu</span></div>",
                t.jb_delay_ms, t.jb_max_delay_ms, (unsigned long)t.concealed_ms,
                (unsigned long)t.jb_dropped, (unsigned long)t.too_late);
    }
    off = appendf(buf, cap, off,
        "<h3 id=\"jitbuf\">Smooth out Wi-Fi gaps</h3>"
        "<form method=\"POST\" action=\"/jitter_buffer\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"form\" value=\"1\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> "
        "Use a jitter buffer on network calls</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\">On by default: evens out network calls, for 40 to 150 ms of extra delay." HINT_FOLD
        "Incoming audio is held briefly and played at an even pace; packets out of order are put "
        "back in place and a missing one is filled in. It uses about 3 KB of memory per call, and "
        "only affects VoIP and board-to-board calls. Applies from the next call." HINT_FOLD_END "</p>",
        rtp_jitter_buffer_get() ? " checked" : "");
    {
        /* Board-wide: both lines share one audio engine. */
        audio_timing_t at;
        audio_timing(&at);
        off = appendf(buf, cap, off,
            "<h3>Audio engine</h3>"
            "<div class=\"statusrow\"><span class=\"label\">Earpiece audio lost</span>"
            "<span><span class=\"pill %s\">%lu ms</span></span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Mic audio lost</span>"
            "<span><span class=\"pill %s\">%lu ms</span></span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Sent without echo cancelling</span>"
            "<span><span class=\"pill %s\">%lu ms</span></span></div>"
            "<div class=\"statusrow\"><span class=\"label\">Slowest frame since the last look</span>"
            "<span>%lu.%lu of 10 ms</span></div>"
            "<p class=\"hint\">Since boot. Audio this board was too busy to play or record "
            "in time, whatever the network did; any of it during a call is a pop or a dropout.</p>",
            at.earpiece_lost_ms ? "busy" : "on", (unsigned long)at.earpiece_lost_ms,
            at.mic_lost_ms ? "busy" : "on", (unsigned long)at.mic_lost_ms,
            at.uncancelled_ms ? "busy" : "on", (unsigned long)at.uncancelled_ms, (unsigned long)(at.work_max_us / 1000),
            (unsigned long)((at.work_max_us % 1000) / 100));
    }
    return appendf(buf, cap, off, "</div>");
}

static int append_diag_tab(char *buf, size_t cap, int off)
{
    static const char *LEVELS[] = { "none", "error", "warn", "info", "debug", "verbose" };
    esp_log_level_t cur = logctl_get_level();

    int diag_num_lines = board_hw_config_get().num_lines;
    char diag_line_opts[128] = "";
    {
        int o = 0;
        for (int l = 0; l < diag_num_lines; l++) {
            o = appendf(diag_line_opts, sizeof(diag_line_opts), o,
                        "<option value=\"%d\">Line %d</option>", l, l + 1);
        }
    }

    bool tmode = telephony_test_enabled();
    bool loop  = audio_test_loopback();
    int tl_n = board_hw_config_get().num_lines;
    char tl_opts[160] = "";
    {
        int o = 0;
        for (int l = 0; l < tl_n && o < (int)sizeof(tl_opts) - 48; l++)
            o += snprintf(tl_opts + o, sizeof(tl_opts) - o,
                          "<option value=\"%d\">%s %d</option>", l,
                          i18n_str("diag.test.line", "Line"), l + 1);
    }

    /* Four sections, each card under its title (DIAG_FOLD_JS, above): the hardware
     * checks first, then the phone's features, then the audio checks, then firmware and logs.
     * The log level is a small card kept at the very top, where it is wanted while testing. */
    off = appendf(buf, cap, off,
        "<nav class=\"diag-nav\"><a href=\"#d-net\">Network &amp; calls</a> <a href=\"#d-hw\">1 &middot; Hardware</a> <a href=\"#d-phone\">2 &middot; Phone features</a> "
        "<a href=\"#d-audio\">3 &middot; Audio</a> <a href=\"#d-fw\">4 &middot; Firmware &amp; logs</a></nav>");
    off = appendf(buf, cap, off,
        "<h2 class=\"diag-sec\" id=\"d-net\">Network and calls</h2><p class=\"hint diag-sec-hint\">The log level, "
        "the Wi-Fi link, and how the last call came through.</p>"
        "<div class=\"diagrow\"><div class=\"card\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill on\">%s</span></div>"
        "<form method=\"POST\" action=\"/log_level\" class=\"settings-form\">"
        "<label>%s <select name=\"level\">",
        i18n_str("diag.logging.title", "Logging"),
        i18n_str("diag.logging.current", "Current level"), logctl_level_name(cur),
        i18n_str("diag.logging.level_label", "Level"));
    for (size_t i = 0; i < sizeof(LEVELS) / sizeof(LEVELS[0]); i++) {
        off = appendf(buf, cap, off,
            "<option value=\"%s\"%s>%s</option>",
            LEVELS[i], ((size_t)cur == i) ? " selected" : "", LEVELS[i]);
    }
    off = appendf(buf, cap, off,
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>"
        "<p class=\"hint\">%s</p></div>",
        i18n_str("diag.logging.set_level", "Set level"),
        i18n_str("diag.logging.hint",
                 "Applies straight away and is kept after a restart. <code>debug</code> adds "
                 "dial pulse timing, hook changes and each step of a call to the log below."));

    /* Network speed: five pings to the router, from the board. */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Network speed</h2>" LIVE_BOX("sig", "Update the signal meter automatically")
        "<p class=\"hint\">Pings your router five times from this board. Under about 30 ms is good; "
        "a slow or lossy result usually means a weak signal, or a Wi-Fi extender between the board and "
        "the router.</p>"
        "<div class=\"statusrow\"><span class=\"label\">Signal now</span><span id=\"sg-now\">...</span></div>"
        "<div style=\"height:10px;border-radius:5px;background:rgba(128,128,128,.25);overflow:hidden;margin:2px 0 6px\">"
        "<div id=\"sg-bar\" style=\"height:100%%;width:0;background:var(--olive,#6b7a3a);transition:width .4s\"></div></div>"
        "<div class=\"statusrow\"><span class=\"label\">Best / worst seen</span><span id=\"sg-mm\">-</span>"
        " <button type=\"button\" id=\"sg-rs\">Reset</button></div>"
        "<p class=\"hint\">Above -60 dBm is strong, -70 is fair, below -75 is weak. Give it a few seconds "
        "after moving the board.</p>"
        "<script>(function(){var n=document.getElementById('sg-now'),b=document.getElementById('sg-bar'),"
        "m=document.getElementById('sg-mm'),rs=document.getElementById('sg-rs'),hi=null,lo=null;"
        "if(!n)return;rs.onclick=function(){hi=lo=null;m.textContent='-';};"
        "function tick(f){if(!f&&(document.hidden||!sgOn()))return;if(tick.b)return;tick.b=1;fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json();}).then(function(s){"
        "var v=s.wifi_rssi;if(typeof v!=='number'||v>=0){n.textContent='not connected';b.style.width='0';return;}"
        "n.textContent=v+' dBm';var p=Math.max(0,Math.min(100,(v+90)*100/50));b.style.width=p+'%%';"
        "if(hi===null||v>hi)hi=v;if(lo===null||v<lo)lo=v;m.textContent=hi+' / '+lo+' dBm';"
        "}).catch(function(){n.textContent='no answer';}).then(function(){tick.b=0;});}"
        "var sgOn=arLiveBox('sig',tick);tick(1);setInterval(function(){tick();},1000);})();</script>"
        "<div class=\"statusrow\"><span class=\"label\">Result</span><span id=\"pt-res\">not run yet</span></div>"
        "<div class=\"toolbar sub\"><button type=\"button\" id=\"pt-go\" class=\"primary\">Run test</button></div>"
        "<script>(function(){var b=document.getElementById('pt-go'),r=document.getElementById('pt-res');"
        "if(!b)return;b.onclick=function(){b.disabled=true;r.textContent='testing...';"
        "fetch('/api/ping_test',{cache:'no-store'}).then(function(x){return x.json();}).then(function(j){"
        "b.disabled=false;if(j.error){r.textContent=j.error;return;}"
        "var v={good:'Good',slow:'Slow',bad:'Bad'}[j.verdict]||j.verdict;"
        "r.textContent=v+' \u2014 '+j.received+' of '+j.sent+' replies, '+j.min_ms+' / '+j.avg_ms+' / '+j.max_ms+"
        "' ms (min / avg / max), router '+j.router+', signal '+j.rssi+' dBm';"
        "}).catch(function(){b.disabled=false;r.textContent='the test failed (no answer from the board)';});};})();"
        "</script></div>");
    /* Right of the speed test: how the last call actually arrived. */
    off = append_call_quality_card(buf, cap, off);
    off = appendf(buf, cap, off, "</div>" /* .diagrow */);
    /* Wi-Fi radio options: for trying a steadier link with a particular router. */
    {
        bool bw20, no_ax;
        wifi_radio_opts_get(&bw20, &no_ax);
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>Wi-Fi radio options</h2>"
            "<p class=\"hint\">For a board whose Wi-Fi keeps dropping. Both are off by default. Change one at a time, "
            "turn on Wi-Fi history below, and compare. The board restarts when you save.</p>"
            "<form method=\"POST\" action=\"/wifi_radio\" class=\"settings-form\">"
            "<label><input type=\"checkbox\" name=\"bw20\" value=\"1\"%s> Use only 20 MHz wide channels</label><br>"
            "<label><input type=\"checkbox\" name=\"no_ax\" value=\"1\"%s> Wi-Fi 4 only (802.11b/g/n, no Wi-Fi 6)</label><br>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save and restart</button></div></form></div>",
            bw20 ? " checked" : "", no_ax ? " checked" : "");
    }
    /* Wi-Fi history: off by default; the graph only appears once it is on. */
    {
        bool hon = wifi_history_enabled();
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>Wi-Fi history</h2>"
            "<p class=\"hint\">Records the signal once a minute, and every disconnect with its reason, to find "
            "out when and why this board's Wi-Fi drops. Kept in memory only (about 15 hours, cleared by a restart). "
            "Off by default.</p>"
            "<form method=\"POST\" action=\"/wifi_history\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"set\" value=\"1\">"
            "<label><input type=\"checkbox\" name=\"on\" value=\"1\"%s> Record Wi-Fi history</label> "
            "<button type=\"submit\">Save</button></form>", hon ? " checked" : "");
        if (hon) {
            off = appendf(buf, cap, off,
                "<canvas id=\"wh-c\" style=\"width:100%%;height:200px;display:block;margin:8px 0\"></canvas>"
                "<div class=\"statusrow\"><span class=\"label\">Summary</span><span id=\"wh-sum\">loading...</span></div>"
                "<div class=\"statusrow\"><span class=\"label\">Access points</span><span id=\"wh-ap\">-</span></div>"
                "<div class=\"statusrow\"><span class=\"label\">Disconnects</span><span id=\"wh-ev\">-</span></div>"
                "<div class=\"toolbar sub\"><button type=\"button\" id=\"wh-rf\">Refresh</button> "
                "<a class=\"button\" href=\"/api/wifi_history?csv=1\">Download CSV</a> "
                "<form method=\"POST\" action=\"/wifi_history\" style=\"display:inline\">"
                "<input type=\"hidden\" name=\"clear\" value=\"1\"><button type=\"submit\">Clear</button></form></div>"
                "<script>(function(){var c=document.getElementById('wh-c');if(!c)return;"
                "var R={1:'unspecified',2:'auth expired',3:'AP left',4:'inactivity',8:'left AP',15:'4-way handshake timeout',"
                "200:'beacon timeout (signal lost)',201:'AP not found',202:'auth failed',204:'handshake timeout',205:'connection failed'};"
                "var PAL=['#6b7a3a','#b0651f','#3a6b7a','#8a3a7a','#7a6b3a'];"
                "function hm(ms){var d=new Date(ms);return ('0'+d.getHours()).slice(-2)+':'+('0'+d.getMinutes()).slice(-2);}"
                "function draw(j){var E=j.e;var base=Date.now()-j.now_up*1000;var S=E.filter(function(e){return e[1]>0&&e[1]<254;});"
                "var dpr=window.devicePixelRatio||1,W=c.clientWidth,H=c.clientHeight;c.width=W*dpr;c.height=H*dpr;"
                "var g=c.getContext('2d');g.scale(dpr,dpr);g.clearRect(0,0,W,H);"
                "var cs=getComputedStyle(document.body),fg=cs.color||'#888';"
                "if(!E.length){document.getElementById('wh-sum').textContent='nothing recorded yet';return;}"
                "var t0=E[0][0],t1=Math.max(j.now_up,E[E.length-1][0]);if(t1<=t0)t1=t0+60;"
                "var L=34,B=18,T=6,Rr=6,pw=W-L-Rr,ph=H-B-T,lo=-95,hi=-30;"
                "function X(t){return L+(t-t0)*pw/(t1-t0);}function Y(v){v=Math.max(lo,Math.min(hi,v));return T+(hi-v)*ph/(hi-lo);}"
                "g.font='11px sans-serif';g.lineWidth=1;g.strokeStyle='rgba(128,128,128,.3)';g.fillStyle=fg;"
                "[-30,-50,-60,-70,-75,-90].forEach(function(v){g.beginPath();g.moveTo(L,Y(v));g.lineTo(W-Rr,Y(v));g.stroke();g.fillText(v,2,Y(v)+4);});"
                "var n=4;for(var i=0;i<=n;i++){var t=t0+(t1-t0)*i/n;g.fillText(hm(base+t*1000),X(t)-14,H-4);}"
                "var aps={},order=[];S.forEach(function(e){var k=('000'+e[3].toString(16)).slice(-4);if(!aps[k]){aps[k]={n:0,ch:e[1],i:order.length};order.push(k);}aps[k].n++;});"
                "g.lineWidth=2;var prev=null;S.forEach(function(e){var k=('000'+e[3].toString(16)).slice(-4);"
                "g.strokeStyle=PAL[aps[k].i%%PAL.length];g.fillStyle=g.strokeStyle;"
                "if(prev&&e[0]-prev[0]<=j.interval*2.5&&prev[3]===e[3]){g.beginPath();g.moveTo(X(prev[0]),Y(prev[2]));g.lineTo(X(e[0]),Y(e[2]));g.stroke();}"
                "else{g.beginPath();g.arc(X(e[0]),Y(e[2]),2,0,7);g.fill();}prev=e;});"
                "var dc=0,ev=[];E.forEach(function(e){if(e[1]===255){dc++;g.strokeStyle='#c0392b';g.lineWidth=1.5;g.beginPath();g.moveTo(X(e[0]),T);g.lineTo(X(e[0]),T+ph);g.stroke();"
                "ev.push(hm(base+e[0]*1000)+' '+(R[e[2]]||('reason '+e[2])));}});"
                "var v=S.map(function(e){return e[2];}),mn=Math.min.apply(null,v),mx=Math.max.apply(null,v),av=Math.round(v.reduce(function(a,b){return a+b;},0)/v.length);"
                "var down=E.filter(function(e){return e[1]===0;}).length;"
                "document.getElementById('wh-sum').textContent=S.length?(S.length+' samples over '+Math.round((t1-t0)/60)+' min: signal '+mn+' to '+mx+' dBm, average '+av+(down?', not connected for '+down+' samples':'')):'no connected samples yet';"
                "document.getElementById('wh-ap').innerHTML=order.map(function(k,i){return '<span style=\"color:'+PAL[i%%PAL.length]+'\">&#9632;</span> ..'+k+' (ch '+aps[k].ch+', '+aps[k].n+' samples)';}).join(' &nbsp; ')||'-';"
                "document.getElementById('wh-ev').textContent=dc?(dc+' (red lines): '+ev.slice(-8).join('; ')):'none recorded';}"
                "function load(){fetch('/api/wifi_history',{cache:'no-store'}).then(function(r){return r.json();}).then(draw).catch(function(){document.getElementById('wh-sum').textContent='no answer';});}"
                "document.getElementById('wh-rf').onclick=load;load();setInterval(function(){if(!document.hidden)load();},60000);})();</script>");
        }
        off = appendf(buf, cap, off, "</div>");
    }


    off = appendf(buf, cap, off, "<h2 class=\"diag-sec\" id=\"d-hw\">1 &middot; Hardware checks</h2><p class=\"hint diag-sec-hint\">The board itself: its parts and chips, the phone line ring generator, and the spare I/O pins.</p>");
    off = append_selftest_card(buf, cap, off);
    /* --- ring --- */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/test/ring\" class=\"settings-form\">"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<select name=\"line\">%s</select>"
        "<select name=\"secs\"><option value=\"2\">2 s</option>"
        "<option value=\"4\" selected>4 s</option><option value=\"8\">8 s</option></select>"
        "<button type=\"submit\">%s</button></div></form></div>",
        i18n_str("diag.test.ring_label", "Ring a phone"),
        i18n_str("diag.test.ring_hint",
                 "Rings the bell on a line, as an incoming call would. Confirms the SLIC's "
                 "ring generator, the bell itself and the wiring in one go. Skipped if that "
                 "handset is already off-hook. &#9888; Don't touch tip/ring while it rings."),
        tl_opts, i18n_str("diag.test.ring_button", "Ring"));

    /* --- ring frequency test --- */
    {
        const uint8_t *hz;
        int n = telephony_ring_test_freqs(&hz);
        char hz_opts[32 * 12] = "";
        int o = 0;
        /* Starts on the saved frequency, so pressing Save can't change it by accident. */
        for (int i = 0; i < n && o < (int)sizeof(hz_opts) - 32; i++)
            o += snprintf(hz_opts + o, sizeof(hz_opts) - o, "<option value=\"%d\"%s>%d Hz</option>",
                          hz[i], hz[i] == board_ring_hz_get(0) ? " selected" : "", hz[i]);
        char rt_saved[128] = "";
        o = 0;
        for (int l = 0; l < tl_n && o < (int)sizeof(rt_saved) - 48; l++)
            o += snprintf(rt_saved + o, sizeof(rt_saved) - o, "%s%s %d: <b id=\"rts%d\">%u</b> Hz",
                          l ? ", " : "", i18n_str("diag.test.line", "Line"), l + 1, l,
                          (unsigned)board_ring_hz_get(l));
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>%s</h2><div class=\"settings-form\">"
            "<p class=\"hint\">%s</p>"
            "<div class=\"toolbar sub\">"
            "<select id=\"rtline\">%s</select>"
            "<button type=\"button\" onclick=\"rtGo(0)\">%s</button>"
            "<select id=\"rthz\">%s</select>"
            "<button type=\"button\" onclick=\"rtGo(document.getElementById('rthz').value)\">%s</button>"
            "<button type=\"button\" onclick=\"rtStop()\">%s</button>"
            "<button type=\"button\" onclick=\"rtSave()\">%s</button></div>"
            "<p class=\"hint\" id=\"rtstat\" aria-live=\"polite\"></p>"
            "<p class=\"hint\">%s %s <span id=\"rtsaved\" aria-live=\"polite\"></span></p></div>"
            "<script>"
            "var RT={step:'%s',one:'%s',gap:'%s',done:'%s',busy:'%s',saved:'%s',nosave:'%s'},rtT=0;"
            "function rtShow(d){var e=document.getElementById('rtstat');clearTimeout(rtT);"
            "if(!d.active){if(rtT)e.textContent=RT.done;rtT=0;return;}"
            "e.textContent=!d.ringing?RT.gap:d.sweep?RT.step.replace('%%1',d.step).replace('%%2',d.steps)"
            ".replace('%%3',d.hz):RT.one.replace('%%3',d.hz);rtT=setTimeout(rtPoll,500);}"
            "function rtPoll(){fetch('/api/ring_test').then(function(r){return r.json();}).then(rtShow)"
            ".catch(function(){rtT=setTimeout(rtPoll,2000);});}"
            "function rtPost(b){return fetch('/test/ring_freq',{method:'POST',headers:"
            "{'Content-Type':'application/x-www-form-urlencoded'},body:b}).then(function(r){return r.json();});}"
            "function rtGo(hz){rtPost('line='+document.getElementById('rtline').value+'&hz='+hz)"
            ".then(function(d){if(d.ok){rtT=1;rtPoll();}else{document.getElementById('rtstat').textContent=RT.busy;}});}"
            "function rtStop(){rtPost('stop=1').then(rtPoll);}"
            "function rtSave(){var l=document.getElementById('rtline').value,h=document.getElementById('rthz').value,"
            "s=document.getElementById('rtsaved');fetch('/ring_freq',{method:'POST',headers:"
            "{'Content-Type':'application/x-www-form-urlencoded'},body:'json=1&line='+l+'&hz='+h})"
            ".then(function(r){return r.json();}).then(function(d){if(!d.ok)throw 0;"
            "document.getElementById('rts'+l).textContent=h;s.textContent=RT.saved;})"
            ".catch(function(){s.textContent=RT.nosave;});}"
            "rtPoll();"
            "</script></div>",
            i18n_str("diag.test.ringfreq_label", "Ring frequency test"),
            i18n_str("diag.test.ringfreq_hint",
                     "For a phone that rings weakly or not at all. Party-line phones often have a "
                     "ringer tuned to one frequency, and a normal ring is 20 Hz. This rings each "
                     "frequency for 3 s with a 2 s pause, about a minute in all, so watch this page "
                     "and note where the bell is clearly loudest. If that isn't 20 Hz, the ringer is "
                     "tuned to it. Ring that frequency alone to confirm, then press Save for this line. "
                     "Still no luck? See the "
                     "<a href=\"https://github.com/InaccurateLabs/Analog-Redial/blob/main/docs/troubleshooting.md#a-phone-wont-ring\" "
                     "target=\"_blank\" rel=\"noopener\">troubleshooting guide</a>. "
                     "&#9888; Don't touch tip/ring while it rings."),
            tl_opts,
            i18n_str("diag.test.ringfreq_sweep", "Step through all"),
            hz_opts,
            i18n_str("diag.test.ringfreq_one", "Ring this one"),
            i18n_str("diag.test.ringfreq_stop", "Stop"),
            i18n_str("diag.test.ringfreq_save", "Save for this line"),
            i18n_str("diag.test.ringfreq_current", "Saved ring frequency:"), rt_saved,
            i18n_str("diag.test.ringfreq_step", "Step %1 of %2: ringing at %3 Hz"),
            i18n_str("diag.test.ringfreq_ringing", "Ringing at %3 Hz"),
            i18n_str("diag.test.ringfreq_gap", "Pause..."),
            i18n_str("diag.test.ringfreq_done", "Finished."),
            i18n_str("diag.test.ringfreq_busy", "That line is in use: hang up and try again."),
            i18n_str("diag.test.ringfreq_saved", "Saved."),
            i18n_str("diag.test.ringfreq_nosave", "Could not save. Try again."));
    }


    /* The spare I/O's latching on/off switches (also on the Dial codes tab, with the dial codes
     * that use them): a new board's J10 and J5 pins checked one at a time. */
    off = append_spare_outputs_card(buf, cap, off, false);

    off = appendf(buf, cap, off, "<h2 class=\"diag-sec\" id=\"d-phone\">2 &middot; Phone features</h2><p class=\"hint diag-sec-hint\">What a caller or a phone does: tones, dialing, and recording or listening to a call.</p>");
    /* --- call-progress tones --- */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/test/progress\" class=\"settings-form\">"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<select name=\"line\">%s</select>"
        "<select name=\"tone\">"
        "<option value=\"dial\">%s</option><option value=\"ringback\">%s</option>"
        "<option value=\"busy\">%s</option><option value=\"reorder\">%s</option>"
        "<option value=\"off\">%s</option></select>"
        "<button type=\"submit\">%s</button></div></form></div>",
        i18n_str("diag.test.progress_label", "Play a call-progress tone"),
        i18n_str("diag.test.progress_hint",
                 "Sends dial tone, ringback, busy or reorder down a line so you can listen on "
                 "the handset. The quickest check that the codec, the SLIC's audio path and "
                 "the earpiece all work &mdash; and that your tone region sounds right. "
                 "Pick <i>Stop</i> to silence it."),
        tl_opts,
        i18n_str("diag.test.tone_dial", "Dial tone"),
        i18n_str("diag.test.tone_ringback", "Ringback"),
        i18n_str("diag.test.tone_busy", "Busy"),
        i18n_str("diag.test.tone_reorder", "Reorder (fast busy)"),
        i18n_str("diag.test.tone_off", "Stop"),
        i18n_str("diag.test.progress_button", "Play"));

    /* --- touch-tone test --- */
    off = appendf(buf, cap, off,
        "<div class=\"diagrow\"><div class=\"card\"><h2>%s</h2><div class=\"settings-form\">"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<select id=\"dtline\">%s</select>"
        "<button type=\"button\" id=\"dtstart\" onclick=\"dtStart()\">%s</button>"
        "<button type=\"button\" id=\"dtskip\" hidden onclick=\"dtPost('action=skip')\">%s</button>"
        "<button type=\"button\" id=\"dtstop\" hidden onclick=\"dtPost('action=stop')\">%s</button></div>"
        "<div id=\"dtkey\" aria-live=\"polite\" hidden style=\"margin:.6em 0\"><span id=\"dtphase\"></span> "
        "<b id=\"dtbig\" style=\"font-size:2.6em;line-height:1;margin-left:.2em\"></b> "
        "<span id=\"dtstep\" class=\"hint\"></span></div>"
        "<p class=\"hint\" id=\"dtmsg\" aria-live=\"polite\"></p>"
        "<div id=\"dtres\" hidden><table class=\"mini\"><thead><tr><th>%s</th><th>%s</th><th>%s</th><th>%s</th></tr></thead>"
        "<tbody id=\"dttab\"></tbody></table>"
        "<div class=\"toolbar sub\">"
        "<button type=\"button\" id=\"dtsave\" hidden onclick=\"dtPost('action=save')\">%s</button>"
        "<a class=\"button\" id=\"dtrep\" hidden href=\"/dtmf_report.txt\" download>%s</a>"
        "<button type=\"button\" id=\"dtcopy\" hidden onclick=\"dtCopy()\">%s</button>"
        "<a class=\"button\" id=\"dtissue\" hidden target=\"_blank\" rel=\"noopener\">%s</a></div>"
        "<textarea id=\"dtlog\" hidden readonly rows=\"8\" style=\"width:100%%;font-family:monospace;font-size:12px;margin-top:.5em\"></textarea></div>"
        "<div class=\"toolbar sub\"><button type=\"button\" id=\"dtstd\" hidden onclick=\"dtStd()\">%s</button></div></div></div>",
        i18n_str("diag.test.dtmf_label", "Touch-tone test"),
        i18n_str("diag.test.dtmf_hint",
                 "For a touch-tone phone that dials wrong numbers or none. Lift the handset, press "
                 "Start, and hold each key shown until the next appears." HINT_FOLD
                 "About a second per key; keep quiet in between. Nothing gets dialed. Afterwards it "
                 "shows how well each key was heard and, if it helps, offers settings for this line. "
                 "It also makes a log you can send in to help more phones work without tuning: "
                 "firmware and board details, tone measurements and about 50 ms of audio per key, "
                 "with no Wi-Fi details or serial number." HINT_FOLD_END),
        tl_opts,
        i18n_str("diag.test.dtmf_start", "Start"),
        i18n_str("diag.test.dtmf_skip", "Skip this key"),
        i18n_str("diag.test.dtmf_stop", "Stop"),
        i18n_str("diag.test.dtmf_col_key", "Key"),
        i18n_str("diag.test.dtmf_col_heard", "Heard as"),
        i18n_str("diag.test.dtmf_col_std", "Standard"),
        i18n_str("diag.test.dtmf_col_rec", "With these settings"),
        i18n_str("diag.test.dtmf_save", "Save for this line"),
        i18n_str("diag.test.dtmf_download", "Download report"),
        i18n_str("diag.test.dtmf_copy", "Copy log"),
        i18n_str("diag.test.dtmf_issue", "Post it on GitHub"),
        i18n_str("diag.test.dtmf_std", "Back to standard settings"));
    off = appendf(buf, cap, off,
        "<script>var DT={noise:'%s',release:'%s',press:'%s',hold:'%s',step:'%s',work:'%s',stopped:'%s',"
        "good:'%s',tuned:'%s',partial:'%s',none:'%s',clip:'%s',nosave:'%s',saved:'%s',busy:'%s',mem:'%s',"
        "skipped:'%s',attach:'%s',std:'%s',pickup:'%s',unreach:'%s',copied:'%s',nocopy:'%s'};",
        i18n_str("diag.test.dtmf_noise", "Keep quiet for a moment..."),
        i18n_str("diag.test.dtmf_release", "Let go of the key"),
        i18n_str("diag.test.dtmf_press", "Press and hold"),
        i18n_str("diag.test.dtmf_hold", "Keep holding"),
        i18n_str("diag.test.dtmf_step", "Key %1 of %2"),
        i18n_str("diag.test.dtmf_work", "Working it out..."),
        i18n_str("diag.test.dtmf_stopped", "Test stopped. Hanging up or dialing also ends it."),
        i18n_str("diag.test.dtmf_good", "This phone works on the standard settings, so there is nothing to change."),
        i18n_str("diag.test.dtmf_tuned", "These settings should get every key working on this phone. Save them, then run the test again or dial a number to check."),
        i18n_str("diag.test.dtmf_partial", "These settings help, but some keys may still fail. Save them and try, and please send the report."),
        i18n_str("diag.test.dtmf_none", "No tones were heard. Check the phone is set to tone, not pulse, and try again."),
        i18n_str("diag.test.dtmf_clip", "Some keys are so loud they clip, which these settings cannot fix."),
        i18n_str("diag.test.dtmf_nosave", "The report could not be saved: there is too little free storage."),
        i18n_str("diag.test.dtmf_saved", "Saved for this line."),
        i18n_str("diag.test.dtmf_busy", "This line is busy. Hang up, pick up again and wait for dial tone, then press Start."),
        i18n_str("diag.test.dtmf_mem", "The board is short of memory right now. Try again in a moment."),
        i18n_str("diag.test.dtmf_skipped", "not tested"),
        i18n_str("diag.test.dtmf_attach", "Please paste the copied log here, or attach dtmf_report.txt."),
        i18n_str("diag.test.dtmf_tuned_now", "This line is using tuned settings."),
        i18n_str("diag.test.dtmf_pickup", "Pick up the handset on this line and wait for dial tone, then press Start."),
        i18n_str("diag.test.dtmf_unreach", "Could not reach the board. Check the connection and try again."),
        i18n_str("diag.test.dtmf_copied", "Log copied. Paste it into an email or a GitHub issue."),
        i18n_str("diag.test.dtmf_nocopy", "Could not copy automatically: select everything in the box above and copy it."));
    off = appendf(buf, cap, off, "%s", DTMF_TEST_JS);

    /* --- rotary dial test --- */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2><div class=\"settings-form\">"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<select id=\"rdline\">%s</select>"
        "<button type=\"button\" id=\"rdstart\" onclick=\"rdStart()\">%s</button>"
        "<button type=\"button\" id=\"rdskip\" hidden onclick=\"rdPost('action=skip')\">%s</button>"
        "<button type=\"button\" id=\"rdstop\" hidden onclick=\"rdPost('action=stop')\">%s</button></div>"
        "<div id=\"rdkey\" aria-live=\"polite\" hidden style=\"margin:.6em 0\"><span>%s</span> "
        "<b id=\"rdbig\" style=\"font-size:2.6em;line-height:1;margin-left:.2em\"></b> "
        "<span id=\"rdstep\" class=\"hint\"></span></div>"
        "<p class=\"hint\" id=\"rdmsg\" aria-live=\"polite\"></p>"
        "<div id=\"rdres\" hidden><p class=\"hint\" id=\"rdsum\"></p>"
        "<table class=\"mini\"><thead><tr><th>%s</th><th>%s</th><th>%s</th><th>%s</th></tr></thead>"
        "<tbody id=\"rdtab\"></tbody></table>"
        "<div class=\"toolbar sub\">"
        "<button type=\"button\" id=\"rdsave\" hidden onclick=\"rdPost('action=save')\">%s</button>"
        "<button type=\"button\" onclick=\"rdCopy()\">%s</button>"
        "<a class=\"button\" id=\"rdissue\" target=\"_blank\" rel=\"noopener\">%s</a></div>"
        "<textarea id=\"rdlog\" hidden readonly rows=\"8\" style=\"width:100%%;font-family:monospace;font-size:12px;margin-top:.5em\"></textarea></div>"
        "<div class=\"toolbar sub\"><button type=\"button\" id=\"rdstd\" hidden onclick=\"rdPost('action=std&line='+rdLine())\">%s</button></div></div></div>",
        i18n_str("diag.test.pulse_label", "Rotary dial test"),
        i18n_str("diag.test.pulse_hint",
                 "For a rotary phone that dials wrong numbers or loses digits. Lift the handset, press "
                 "Start, and dial each digit shown." HINT_FOLD
                 "Six digits, about half a minute. Let the dial run back by itself, and wait for the next "
                 "digit. Nothing gets dialed. It times the dial's pulses and, if the standard limits don't "
                 "fit, offers limits for this line. Dials differ by country and slow down with age: the "
                 "report helps more phones work without tuning, and holds only timings and the firmware version." HINT_FOLD_END),
        tl_opts,
        i18n_str("diag.test.dtmf_start", "Start"),
        i18n_str("diag.test.pulse_skip", "Skip this digit"),
        i18n_str("diag.test.dtmf_stop", "Stop"),
        i18n_str("diag.test.pulse_dial", "Dial"),
        i18n_str("diag.test.pulse_col_digit", "Digit"),
        i18n_str("diag.test.pulse_col_cur", "Counted now"),
        i18n_str("diag.test.pulse_col_rec", "With these limits"),
        i18n_str("diag.test.pulse_col_ms", "Pulse length"),
        i18n_str("diag.test.dtmf_save", "Save for this line"),
        i18n_str("diag.test.pulse_copy", "Copy report"),
        i18n_str("diag.test.dtmf_issue", "Post it on GitHub"),
        i18n_str("diag.test.pulse_std", "Back to standard limits"));
    off = appendf(buf, cap, off,
        "<script>var RD={step:'%s',stopped:'%s',good:'%s',tuned:'%s',slow:'%s',unclear:'%s',saved:'%s',busy:'%s',"
        "mem:'%s',skipped:'%s',miss:'%s',std:'%s',pickup:'%s',unreach:'%s',copied:'%s',nocopy:'%s',sum:'%s',lim:'%s'};",
        i18n_str("diag.test.pulse_step", "Digit %1 of %2"),
        i18n_str("diag.test.pulse_stopped", "Test stopped. Hanging up also ends it."),
        i18n_str("diag.test.pulse_good", "This dial fits the standard limits with room to spare, so there is nothing to change."),
        i18n_str("diag.test.pulse_tuned", "These limits fit this dial. Save them, then dial a number to check."),
        i18n_str("diag.test.pulse_slow", "This dial is slower than any setting allows, so some digits may still be lost. It may need cleaning and oiling. Save the limits to get as close as possible, and please send the report."),
        i18n_str("diag.test.pulse_unclear", "Too few digits came out as dialed to measure this dial. Run the test again, dialing each digit shown, and please send the report if it happens twice."),
        i18n_str("diag.test.dtmf_saved", "Saved for this line."),
        i18n_str("diag.test.dtmf_busy", "This line is busy. Hang up, pick up again and wait for dial tone, then press Start."),
        i18n_str("diag.test.dtmf_mem", "The board is short of memory right now. Try again in a moment."),
        i18n_str("diag.test.dtmf_skipped", "not tested"),
        i18n_str("diag.test.pulse_miss", "not as dialed"),
        i18n_str("diag.test.pulse_tuned_now", "This line is using tuned limits: %1."),
        i18n_str("diag.test.dtmf_pickup", "Pick up the handset on this line and wait for dial tone, then press Start."),
        i18n_str("diag.test.dtmf_unreach", "Could not reach the board. Check the connection and try again."),
        i18n_str("diag.test.pulse_copied", "Report copied. Paste it into an email or a GitHub issue."),
        i18n_str("diag.test.dtmf_nocopy", "Could not copy automatically: select everything in the box above and copy it."),
        i18n_str("diag.test.pulse_sum", "This dial: pulses %1 ms long, %2 ms apart, %3 a second. Accepted now: %4. Suggested: %5."),
        i18n_str("diag.test.pulse_lim", "pulses of %1 to %2 ms, a digit ends after %3 ms"));
    off = appendf(buf, cap, off, "%s", PULSE_TEST_JS);


    off = append_callcap_card(buf, cap, off);
    off = append_livestream_card(buf, cap, off);
    off = appendf(buf, cap, off, "</div>" /* .diagrow */);

    off = appendf(buf, cap, off, "<h2 class=\"diag-sec\" id=\"d-audio\">3 &middot; Audio checks</h2><p class=\"hint diag-sec-hint\">The sound path: the earpiece, the microphone and the voice effects.</p>");
    /* Tone generator: same audio_tx_burst() the off-hook alert and AEC
     * echo-probe/sweep bring-up commands already use (see bringup.c's
     * `tone` console command, the same feature, console-only until now) --
     * a real, distinct tone out the earpiece confirms the DAC/amp path end
     * to end, which the loopback test below deliberately doesn't (that stays inside
     * the chip, digital TX->RX, never touches the codec at all). */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s</h2>"
        "<form method=\"POST\" action=\"/test/tone\" class=\"settings-form\">"
        "<label>%s <select name=\"line\">%s</select></label>"
        "<label>%s <input type=\"number\" name=\"hz\" value=\"1000\" min=\"20\" max=\"20000\" required></label>"
        "<label>%s <input type=\"number\" name=\"ms\" value=\"1000\" min=\"50\" max=\"5000\" required></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
        "</form>"
        "<p class=\"hint\">%s</p></div>",
        i18n_str("diag.tone.title", "Tone generator"),
        i18n_str("status.line.title_bare", "Line"), diag_line_opts,
        i18n_str("diag.tone.hz_label", "Frequency (Hz)"),
        i18n_str("diag.tone.ms_label", "Duration (ms, max 5000)"),
        i18n_str("diag.tone.button", "Play"),
        i18n_str("diag.tone.hint",
                 "Plays one tone in that line's earpiece. Pick up the handset first to hear it."));

    /* Mic record test: captures raw uplink PCM (audio_rx_read(), the exact
     * path AEC/VoIP uplink also reads from) straight to a WAV via the same
     * write-header-now-patch-sizes-later pattern used elsewhere in this
     * file (convert_and_write()/build_wav_header() above) -- an actual
     * listen-back test of the mic path end to end, not just a live level
     * number, which wouldn't tell you if what's picked up actually sounds
     * right (muffled, clipping, wrong gain). Fixed filename per line
     * (overwrites on each run, like the AM greeting) so this doesn't pile
     * up recordings under a real user-facing name. */
    for (int l = 0; l < diag_num_lines; l++) {
        char fname[32];
        snprintf(fname, sizeof(fname), "diag_mic_test_l%d.wav", l);
        uint8_t probe; size_t got;
        bool have = (storage_read(fname, &probe, sizeof(probe), &got) == ESP_OK);
        char player_row[220] = "";
        if (have) {
            snprintf(player_row, sizeof(player_row),
                "<div class=\"statusrow\"><span class=\"label\">%s</span>"
                "<span><audio controls preload=\"none\" src=\"/media/%s?inline=1\"></audio></span></div>",
                i18n_str("diag.mic.last", "Last recording"), fname);
        }
        char line_h3[24];
        snprintf(line_h3, sizeof(line_h3), i18n_str("status.line.title", "Line %d"), l + 1);
        off = appendf(buf, cap, off,
            "%s<h3>%s</h3>"
            "<form method=\"POST\" action=\"/test/mic_record\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<label>%s <input type=\"number\" name=\"secs\" value=\"3\" min=\"1\" max=\"8\" required></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">%s</button></div>"
            "</form>%s",
            (l == 0) ? "<div class=\"card\"><h2>Mic record test</h2>" : "",
            line_h3, l,
            i18n_str("diag.mic.secs_label", "Seconds to record"),
            i18n_str("diag.mic.button", "Record"),
            player_row);
    }
    if (diag_num_lines > 0) {
        off = append_hint(buf, cap, off,
            i18n_str("diag.mic.hint_lead",
                     "Pick up that line's handset (off-hook) BEFORE submitting — otherwise "
                     "it silently records digital silence, not an error."),
            i18n_str("diag.mic.hint_detail",
                     "The mic path isn't routed on-hook, same requirement as the Echo "
                     "Cancellation Measure button above — an on-hook run produces a flat, "
                     "all-zero file with no crash or error, easy to mistake for the test not "
                     "working. Records straight from that line's mic (through the AEC/uplink "
                     "audio path, same source VoIP would encode) to a WAV, blocking the page "
                     "for the duration — speak into the handset while it's running. Play it "
                     "back above to check it sounds right (level, clarity, no clipping). Each "
                     "run overwrites that line's previous test recording."));
        off = appendf(buf, cap, off, "</div>");
    }

    off = append_fx_diag_card(buf, cap, off);

    off = appendf(buf, cap, off, "<h2 class=\"diag-sec\" id=\"d-fw\">4 &middot; Firmware and logs</h2><p class=\"hint diag-sec-hint\">Flashing, the test-harness switches and the board's log.</p>");
    off = append_flash_help_card(buf, cap, off);

    /* Harness-only switches: these change how the board behaves rather than
     * exercising hardware, and normal users never need them. */
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Test harness (advanced)</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<form method=\"POST\" action=\"/test/mode\" style=\"display:inline\">"
        "<input type=\"hidden\" name=\"on\" value=\"1\"><button type=\"submit\">%s</button></form>"
        "<form method=\"POST\" action=\"/test/mode\" style=\"display:inline\">"
        "<input type=\"hidden\" name=\"on\" value=\"0\"><button type=\"submit\">%s</button></form>"
        "</div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span class=\"pill %s\">%s</span></div>"
        "<p class=\"hint\">%s</p>"
        "<div class=\"toolbar sub\">"
        "<form method=\"POST\" action=\"/test/loopback\" style=\"display:inline\">"
        "<input type=\"hidden\" name=\"on\" value=\"1\"><button type=\"submit\">%s</button></form>"
        "<form method=\"POST\" action=\"/test/loopback\" style=\"display:inline\">"
        "<input type=\"hidden\" name=\"on\" value=\"0\"><button type=\"submit\">%s</button></form>"
        "</div></div>",
        i18n_str("diag.test.injection", "Handset injection"),
        tmode ? "on" : "off", tmode ? "ENABLED" : "off",
        i18n_str("diag.test.injection_hint",
                 "Lets the automated test harness fake a handset &mdash; off-hook, hang-up, "
                 "dialed digits &mdash; with no phone attached. Leave <b>off</b> for normal use."),
        i18n_str("aec.enable", "Enable"), i18n_str("aec.disable", "Disable"),
        i18n_str("diag.test.loopback", "Audio TX&rarr;RX loopback"),
        loop  ? "on" : "off", loop  ? "ENABLED" : "off",
        i18n_str("diag.test.loopback_hint",
                 "Feeds synthesized TX audio straight back into the RX detector, so the harness "
                 "can confirm a tone or DTMF digit was produced without a handset. This is a "
                 "digital loop &mdash; it does <i>not</i> test the codec's analog path. Leave "
                 "<b>off</b> for normal use. Protocol and host runner: <code>firmware/test/</code>."),
        i18n_str("aec.enable", "Enable"), i18n_str("aec.disable", "Disable"));


    /* Full debug log -- moved here from the Status page (which now only
     * shows the much shorter activity panel, see append_activity_panel())
     * since Diagnostics already has the log-level controls right above and
     * is a much more natural home for the verbose raw log than the
     * at-a-glance Status page. append_log_panel()/append_log_line() and the
     * /api/log endpoint are unchanged, just called from here instead. */
    size_t log_cap = 8200;
    char *log_snapshot = malloc(log_cap);
    if (log_snapshot) {
        logbuf_snapshot(log_snapshot, log_cap);
        off = append_log_panel(buf, cap, off, log_snapshot);
        free(log_snapshot);
    }
    off = appendf(buf, cap, off, "%s", DIAG_FOLD_JS);
    return off;
}

/* Renders just the <table> (or "none yet") for one backend's file list --
 * shared by the microSD and internal-flash cards below, since the row
 * markup (name/size/play/download/delete) doesn't depend on which backend
 * the entries came from. */

/* Tiny in-RAM cache of computed durations, keyed on name+size (size doubles
 * as a cheap invalidation check -- a file getting replaced under the same
 * name almost always changes size; the rare same-size replacement shows a
 * stale duration until reboot, an acceptable display nicety tradeoff, not
 * something worth a real mtime/hash check for). Round-robins over a fixed
 * array rather than anything fancier -- a personal phone's file count fits
 * easily, and even a full linear scan of it is nothing next to one SD file
 * open. Cleared on reboot only (no persistence): recomputing after a
 * restart is cheap relative to the flash wear or NVS-slot churn of
 * persisting it. */
#define WAV_DURATION_CACHE_N 128   /* the built-in clips alone are over 50 files */
#define DUR_NONE 0xFFFFFFFFu        /* the file isn't a WAV we can measure: remembered too */
/* 12 bytes an entry: a hash of the name, the size, and the length in tenths of a second. (It held
 * the name and the text, 100 bytes each, and 48 of them: fewer than the files on a board that has
 * the weather and speech clips, so every page load missed every file and took 10 s.) A hash clash
 * could show another file's length: harmless, and the size has to match as well. */
typedef struct {
    uint32_t hash;   /* 0 = unused */
    uint32_t size;
    uint32_t tenths;
} wav_duration_cache_entry_t;
static wav_duration_cache_entry_t s_dur_cache[WAV_DURATION_CACHE_N];
static size_t s_dur_cache_next; /* round-robin eviction cursor */

static uint32_t dur_name_hash(const char *name)
{
    uint32_t h = 2166136261u;   /* FNV-1a */
    for (; *name; name++) h = (h ^ (uint8_t)*name) * 16777619u;
    return h ? h : 1;
}

static bool dur_cache_get(const char *name, size_t size, uint32_t *tenths)
{
    uint32_t h = dur_name_hash(name);
    for (size_t i = 0; i < WAV_DURATION_CACHE_N; i++) {
        if (s_dur_cache[i].hash == h && s_dur_cache[i].size == size) {
            *tenths = s_dur_cache[i].tenths;
            return true;
        }
    }
    return false;
}

static void dur_cache_put(const char *name, size_t size, uint32_t tenths)
{
    /* An entry for this name with another size means the file changed: replace it, so there's one
     * entry per name rather than dead ones for files re-recorded under the same name. */
    uint32_t h = dur_name_hash(name);
    for (size_t i = 0; i < WAV_DURATION_CACHE_N; i++) {
        if (s_dur_cache[i].hash == h) {
            s_dur_cache[i].size = (uint32_t)size;
            s_dur_cache[i].tenths = tenths;
            return;
        }
    }
    wav_duration_cache_entry_t *e = &s_dur_cache[s_dur_cache_next];
    s_dur_cache_next = (s_dur_cache_next + 1) % WAV_DURATION_CACHE_N;
    e->hash = h;
    e->size = (uint32_t)size;
    e->tenths = tenths;
}

static void dur_format(uint32_t tenths, char *out, size_t out_len)
{
    if (tenths == DUR_NONE) { out[0] = '\0'; return; }
    double secs = tenths / 10.0;
    if (secs >= 60.0) snprintf(out, out_len, "%u:%02u", (unsigned)(secs / 60), (unsigned)secs % 60);
    else snprintf(out, out_len, "%.1fs", secs);
}

/* Reads a stored WAV's header to compute its duration, formats it, and
 * caches the result (see dur_cache_get/put above) so a page revisited
 * without that file changing skips the read+parse entirely. On a cache
 * miss: tries WAV_DURATION_SCAN_BYTES (512) first -- this project's own
 * files (recorder.c output, converted uploads) have a plain ~44-byte
 * canonical header, so that's normally enough on the first try, which
 * matters a lot on this board's SPI-mode microSD (real per-file-open
 * overhead, not just transfer time) -- and only reaches for the full
 * UPLOAD_HEADER_SCAN_BYTES (8192) if that comes up short. That fallback is
 * load-bearing, not defensive: this project's own operator.wav is
 * generated with a "FLLR" filler chunk pushing the data chunk out to
 * ~4096 bytes (confirmed live, 512 alone silently produced a blank
 * duration for it), so some real files here genuinely need the bigger
 * scan. audio_wav_parse() is a tolerant chunk walker (see its own doc
 * comment) that returns false either way if the buffer runs out before
 * finding `data` -- can't distinguish "just needs more bytes" from
 * "not a WAV at all" from that alone, so the fallback re-reads for both,
 * but only the genuinely-large-header case pays for it twice; a
 * corrupt/non-WAV file just fails fast both times. Both scan sizes are
 * heap-allocated, never a stack array (see UPLOAD_HEADER_SCAN_BYTES's own
 * doc comment on why that matters on this task specifically). Blank
 * output (not an error) for anything that never parses as PCM WAV -- this
 * is a display nicety, not something worth failing the whole page render
 * over. */
static void wav_duration_str(const char *name, size_t size, char *out, size_t out_len)
{
    out[0] = '\0';
    uint32_t cached;
    if (dur_cache_get(name, size, &cached)) { dur_format(cached, out, out_len); return; }

    audio_wav_info_t wav;
    bool ok = false;
    size_t scan_sizes[2] = { WAV_DURATION_SCAN_BYTES, UPLOAD_HEADER_SCAN_BYTES };
    for (size_t pass = 0; pass < 2 && !ok; pass++) {
        uint8_t *header = malloc(scan_sizes[pass]);
        if (!header) break;
        size_t got = 0;
        esp_err_t err = storage_read(name, header, scan_sizes[pass], &got);
        bool short_read = (got < scan_sizes[pass]); /* true EOF -- see below */
        if (err == ESP_OK && got > 0) {
            ok = audio_wav_parse(header, got, &wav) && wav.sample_rate != 0 &&
                 wav.channels != 0 && wav.bits_per_sample >= 8;
        }
        free(header);
        /* A short read means true EOF -- a bigger buffer can't find bytes
         * that aren't in the file, so don't bother with the fallback pass
         * in that case (also covers the storage_read() failure/empty case,
         * where got stays 0 < scan_sizes[pass]). */
        if (!ok && short_read) break;
    }
    if (!ok) { dur_cache_put(name, size, DUR_NONE); return; }

    double secs = (double)wav.data_bytes /
        ((double)wav.sample_rate * wav.channels * (wav.bits_per_sample / 8));
    uint32_t tenths = (uint32_t)(secs * 10.0 + 0.5);
    /* Shown as before: seconds to a tenth under a minute, else m:ss (truncated). */
    if (secs >= 60.0) snprintf(out, out_len, "%u:%02u", (unsigned)(secs / 60), (unsigned)secs % 60);
    else snprintf(out, out_len, "%.1fs", secs);
    dur_cache_put(name, size, tenths);
}

/* Parses a recording filename in telephony.c's rec_name_timestamped()/
 * rec_name_voicemail() format -- "rec_YYYYMMDD_HHMMSSZ.wav" or
 * "voicemail_YYYYMMDD_HHMMSSZ.wav" once the system clock has synced via
 * SNTP -- into a readable "YYYY-MM-DD HH:MM UTC" timestamp. Before sync,
 * those functions instead name the file "rec_boot<ms>.wav"/
 * "voicemail_boot<ms>.wav" (no real date embedded, just a boot-relative tag
 * to avoid collisions); for that shape this reports "recorded before clock
 * sync" rather than trying to parse a date out of it. Blank output (not an
 * error) for anything matching neither shape -- a display nicety for the
 * Recordings page's "Recorded" column, not worth failing the row render
 * over. */
/* UTC calendar fields -> epoch seconds. newlib has no timegm(), and
 * mktime() is wrong here because it interprets its input as *local* time --
 * which would double-apply the timezone offset. Standard days-from-civil
 * arithmetic, valid across the whole range we care about. */
static time_t utc_fields_to_epoch(int y, int mo, int d, int h, int mi, int s)
{
    y -= (mo <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + (long)doe - 719468;
    return (time_t)(days * 86400L + h * 3600L + mi * 60L + s);
}

static void format_recording_timestamp(const char *name, char *out, size_t len)
{
    if (len == 0) return;
    out[0] = '\0';

    const char *p;
    if (strncmp(name, "rec_", 4) == 0) p = name + 4;
    else if (strncmp(name, "voicemail_", 10) == 0) p = name + 10;
    else return;

    if (strncmp(p, "boot", 4) == 0) {
        snprintf(out, len, "recorded before clock sync");
        return;
    }

    int y, mo, d, h, mi, s;
    /* Names written since 2026-10-01 are local wall-clock time and have no
     * suffix; older ones ended in "Z" and were UTC. Both parse the same --
     * only the trailing Z tells them apart, and only the old ones need
     * converting for display. */
    bool is_utc = false;
    if (sscanf(p, "%4d%2d%2d_%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) != 6) return;
    {
        const char *z = strchr(p, '_');
        if (z && strlen(z) >= 8 && z[7] == 'Z') is_utc = true;
    }
    if (!is_utc) {
        snprintf(out, len, "%04d-%02d-%02d %02d:%02d", y, mo, d, h, mi);
        return;
    }

    /* Filenames are UTC on purpose -- unambiguous and sortable, and they
     * must not shift if the timezone setting changes later. Display is a
     * different question: show it in the zone the owner actually lives in
     * (Settings -> General -> Timezone). timegm() turns the parsed UTC
     * fields back into an epoch without consulting TZ, which is exactly
     * what mktime() would get wrong here. */
    time_t epoch = utc_fields_to_epoch(y, mo, d, h, mi, s);
    struct tm local;
    if (epoch != (time_t)-1 && localtime_r(&epoch, &local)) {
        strftime(out, len, "%Y-%m-%d %H:%M %Z", &local);
    } else {
        snprintf(out, len, "%04d-%02d-%02d %02d:%02d UTC", y, mo, d, h, mi);
    }
}

/* Shared table renderer for both the Settings -> Storage file manager
 * (unfiltered, no "Recorded" column -- it lists every kind of file, not just
 * timestamped recordings) and the Recordings page (filtered to `name_prefix`
 * -- "rec_", see is_user_recording() -- with `show_recorded` on). One code
 * path, not two near-duplicate table builders. `name_prefix` NULL/"" means
 * no filtering. `return_to` is embedded as each row's delete form's hidden
 * "return_to" field so media_delete_handler() sends the browser back to
 * whichever page it was deleted from (/recordings vs /settings?tab=storage)
 * instead of always assuming Settings -- see that handler's own comment. */
/* "rec_" as `name_prefix` is a sentinel for "any user recording" -- both
 * is_user_recording() prefixes ("rec_" and "voicemail_"), not a literal
 * strncmp -- so the Recordings page (the only caller that passes it, see
 * append_storage_table()'s own doc comment) shows voicemails alongside 211
 * archives without every other name_prefix caller needing to know that. */
static bool storage_table_matches(const char *name, const char *name_prefix)
{
    if (!name_prefix || !name_prefix[0]) return true;
    if (strcmp(name_prefix, "rec_") == 0) return is_user_recording(name);
    return strncmp(name, name_prefix, strlen(name_prefix)) == 0;
}

/* The built-in clips the board installs by itself (phrases, number words, hunt and coin prompts): the
 * Storage page folds each kind into one row, so a page isn't 50 rows of clips nobody picked, and
 * doesn't open every one to read its length. Names only: nothing is read to group them. */
#define STORAGE_GROUPS 4
static const struct { const char *id, *label; } STORAGE_GROUP[STORAGE_GROUPS] = {
    { "ph", "Phone phrases" }, { "num", "Number words" }, { "hunt", "Scavenger hunt clips" }, { "coin", "Payphone coin prompts" },
};
static char s_storage_open[8];   /* the group the page was asked to list in full ("" = none) */

static int storage_group_of(const char *name)
{
    if (strncmp(name, "ph_", 3) == 0) return 0;
    if (strcmp(name, "point.wav") == 0 || (name[0] >= '0' && name[0] <= '9' && strcmp(name + 1, ".wav") == 0)) return 1;
    if (strncmp(name, "hunt_", 5) == 0) return 2;
    if (strncmp(name, "coin_", 5) == 0) return 3;
    return -1;
}

static int append_storage_table(char *buf, size_t cap, int off,
                                storage_entry_t *entries, size_t n,
                                const char *name_prefix, bool show_recorded,
                                const char *return_to)
{
    if (!s_viewer_signed_in) {
        /* The file names and timestamps of recordings are as private as the
         * audio. */
        return appendf(buf, cap, off,
            "<p class=\"hint\"><a href=\"/login?then=/settings%%3Ftab%%3Dstorage\">Sign in</a> "
            "to see, play, download or delete stored files.</p>");
    }
    size_t shown = 0;
    bool grouping = !name_prefix || !name_prefix[0];
    size_t gcount[STORAGE_GROUPS] = { 0 }, gbytes[STORAGE_GROUPS] = { 0 };
    bool gshown[STORAGE_GROUPS] = { false };
    for (size_t i = 0; i < n; i++) {
        if (!storage_table_matches(entries[i].name, name_prefix)) continue;
        shown++;
        int g = grouping ? storage_group_of(entries[i].name) : -1;
        if (g >= 0) { gcount[g]++; gbytes[g] += entries[i].size; }
    }
    if (shown == 0) {
        off = appendf(buf, cap, off,
            "<div class=\"empty\">%s</div>", i18n_str("dialcodes.none_yet", "none yet"));
        return off;
    }
    char recorded_th[48] = "";
    if (show_recorded) {
        snprintf(recorded_th, sizeof(recorded_th), "<th>%s</th>",
                 i18n_str("storage.col_recorded", "Recorded"));
    }
    /* One <form> wraps the whole table so a header "select all" checkbox
     * and a "Delete selected" button can bulk-POST to /media_delete_bulk,
     * while each row's own delete button keeps working unchanged by
     * overriding the target via formaction/formmethod (HTML5 lets a
     * specific submit button redirect its own submission elsewhere without
     * needing a nested <form>, which isn't legal HTML). No id needed on
     * the form/table -- the header checkbox and the bulk button both find
     * their own table via closest(), so this is safe to render more than
     * once on the same page (Settings -> Storage's SD + internal tables). */
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/media_delete_bulk\">"
        "<input type=\"hidden\" name=\"return_to\" value=\"%s\">"
        "<table><tr><th><input type=\"checkbox\" title=\"%s\" "
        "onclick=\"this.closest('table').querySelectorAll('input[name=names]')."
        "forEach(function(c){c.checked=this.checked}, this)\"></th>"
        "<th>%s</th>%s<th>%s</th><th>%s</th><th>%s</th><th></th><th></th></tr>",
        return_to, i18n_str("storage.select_all", "Select all"),
        i18n_str("storage.col_name", "Name"), recorded_th,
        i18n_str("storage.col_size", "Size"), i18n_str("storage.col_length", "Length"),
        i18n_str("storage.col_play", "Play"));
    for (size_t i = 0; i < n && off > 0 && (size_t)off < cap; i++) {
        if (!storage_table_matches(entries[i].name, name_prefix)) continue;
        int grp = grouping ? storage_group_of(entries[i].name) : -1;
        if (grp >= 0) {
            bool is_open = strcmp(s_storage_open, STORAGE_GROUP[grp].id) == 0;
            if (!gshown[grp]) {
                gshown[grp] = true;
                char gsz[16];
                fmt_bytes(gbytes[grp], gsz, sizeof(gsz));
                const char *rt = strstr(return_to, "?") ? return_to : "/settings?tab=storage";
                off = appendf(buf, cap, off,
                    "<tr><td></td><td colspan=\"5\"><b>%s</b>: %u files, %s (installed by the board) "
                    "<a href=\"%s%s%s\">%s</a></td><td></td></tr>",
                    STORAGE_GROUP[grp].label, (unsigned)gcount[grp], gsz, rt, is_open ? "" : "&amp;open=",
                    is_open ? "" : STORAGE_GROUP[grp].id, is_open ? "hide the files" : "show the files");
            }
            if (!is_open) continue;
        }
        char sz[16];
        char dur[16];
        char play[200];
        char recorded[32] = "";
        /* Names come from uploads: escaped for the page, encoded for links. */
        char name_h[STORAGE_MAX_NAME * 6], name_u[STORAGE_MAX_NAME * 3];
        html_escape(entries[i].name, name_h, sizeof(name_h));
        url_encode_path(entries[i].name, name_u, sizeof(name_u));
        if (is_wav_name(entries[i].name) || is_mp3_name(entries[i].name)) {
            snprintf(play, sizeof(play),
                "<audio controls preload=\"none\" src=\"/media/%s?inline=1\"></audio>",
                name_u);
            /* wav_duration_str() reads a RIFF/WAV header -- doesn't apply to
             * MP3's frame-based format, and the browser's own <audio>
             * element shows its duration once loaded anyway, so this just
             * stays blank rather than computing/guessing one. */
            if (is_wav_name(entries[i].name)) wav_duration_str(entries[i].name, entries[i].size, dur, sizeof(dur));
            else dur[0] = '\0';
        } else {
            play[0] = '\0';
            dur[0] = '\0';
        }
        if (show_recorded) format_recording_timestamp(entries[i].name, recorded, sizeof(recorded));
        char recorded_td[48] = "";
        if (show_recorded) snprintf(recorded_td, sizeof(recorded_td), "<td>%s</td>", recorded);
        char delete_confirm[STORAGE_MAX_NAME + 32], confirm_h[sizeof(delete_confirm) * 6];
        snprintf(delete_confirm, sizeof(delete_confirm), i18n_str("storage.delete_confirm", "Delete %s?"),
                 entries[i].name);
        html_escape(delete_confirm, confirm_h, sizeof(confirm_h));
        /* The confirmation text rides in a data attribute rather than being
         * spliced into JavaScript, so no name can break out of it. */
        off = appendf(buf, cap, off,
            "<tr><td><input type=\"checkbox\" name=\"names\" value=\"%s\"></td>"
            "<td><code>%s</code></td>%s<td>%s</td><td>%s</td><td>%s</td>"
            "<td><a href=\"/media/%s\">%s</a></td>"
            "<td><button type=\"submit\" formaction=\"/media_delete/%s\" formmethod=\"POST\" "
            "data-confirm=\"%s\" onclick=\"return confirm(this.dataset.confirm)\">%s</button></td></tr>",
            name_h, name_h, recorded_td,
            fmt_bytes(entries[i].size, sz, sizeof(sz)), dur, play,
            name_u, i18n_str("storage.download", "download"),
            name_u, confirm_h, i18n_str("storage.delete", "delete"));
    }
    /* "Delete selected" -- also doubles as "delete all" (check the header
     * box, then click this) rather than needing a second, separate button
     * and endpoint for that. Confirms with the actual count so there's no
     * doubt how many are about to go; refuses to submit with zero checked
     * rather than silently no-op'ing on the server. */
    char bulk_confirm_js[256];
    snprintf(bulk_confirm_js, sizeof(bulk_confirm_js),
        "var n=this.closest('table').querySelectorAll('input[name=names]:checked').length;"
        "if(!n){alert('%s');return false;}"
        "return confirm(n+' %s');",
        i18n_str("storage.bulk_none_selected", "No files selected."),
        i18n_str("storage.bulk_confirm_suffix", "file(s) will be deleted. Continue?"));
    off = appendf(buf, cap, off,
        "<tr><td colspan=\"8\"><button type=\"submit\" onclick=\"%s\">%s</button></td></tr>",
        bulk_confirm_js, i18n_str("storage.delete_selected", "Delete selected"));
    off = appendf(buf, cap, off, "</table></form>");
    return off;
}

/* Last self-test result, shown on the Storage tab's card-info card (below)
 * so it doesn't just vanish into a plain-text response the moment either
 * self-test button is clicked. Lives here (not sdcard.c) since it's purely
 * a display concern -- see sdcard_selftest()'s own doc comment for why
 * this write/read/verify/speed round-trip is the practical stand-in for
 * the SMART-style health check SD cards don't actually expose. Not
 * persisted across reboot; harmless race if two requests land at once
 * (worst case, one's display update briefly loses to the other's), not
 * worth a lock for a status string only one admin is likely looking at at
 * a time. Set from test_sd_handler()/sd_selftest_ui_handler() below, via
 * their shared run_sd_selftest() helper. */
static char s_sd_selftest_result[96] = "";

/* JEDEC-assigned SD manufacturer IDs, the common ones -- see sdcard.h's
 * sdcard_info_t doc comment. Short/curated on purpose, same reasoning as
 * UI_LANGUAGES/UI_TIMEZONES above: an ID missing here just shows as its
 * raw hex value instead of a name, a safe, obvious gap rather than a wrong
 * guess. Not an official/complete JEDEC list -- assembled from what
 * publicly circulates in SD card identification tools and driver source. */
typedef struct { int id; const char *name; } sd_mfg_t;
static const sd_mfg_t SD_MANUFACTURERS[] = {
    { 0x01, "Panasonic" }, { 0x02, "Kioxia/Toshiba" }, { 0x03, "SanDisk" },
    { 0x1b, "Samsung" }, { 0x1d, "AData" }, { 0x27, "Phison" },
    { 0x28, "Lexar" }, { 0x31, "Silicon Power" }, { 0x41, "Kingston" },
    { 0x74, "Transcend" }, { 0x82, "Sony" },
};
#define SD_MANUFACTURERS_N (sizeof(SD_MANUFACTURERS) / sizeof(SD_MANUFACTURERS[0]))

static const char *sd_manufacturer_name(int mfg_id)
{
    for (size_t i = 0; i < SD_MANUFACTURERS_N; i++) {
        if (SD_MANUFACTURERS[i].id == mfg_id) return SD_MANUFACTURERS[i].name;
    }
    return NULL;
}

/* SD Association's own capacity tiers (not derived from the CSD version
 * field -- that only tells byte- vs. block-addressing, not which marketing
 * tier a card's label says -- capacity is what "SDHC"/"SDXC" actually mean
 * on a real card). Boundaries per the spec: SDSC <=2GB, SDHC <=32GB, SDXC
 * up to 2TB. */
static const char *sd_type_name(uint64_t bytes)
{
    if (bytes > 32ULL * 1024 * 1024 * 1024) return "SDXC";
    if (bytes > 2ULL * 1024 * 1024 * 1024) return "SDHC";
    return "SDSC";
}

/* microSD card identification + last self-test result + the Format button.
 * Read-only identification (name/manufacturer/type/speed) is always safe to
 * show; Format is real, irreversible data loss, gated by its own confirm()
 * -- same pattern as Factory Reset (Settings -> Hardware). */
static int append_sdcard_info_card(char *buf, size_t cap, int off)
{
    sdcard_info_t info;
    if (!sdcard_get_info(&info)) return off;

    const char *mfg = sd_manufacturer_name(info.mfg_id);
    char mfg_str[24];
    if (mfg) snprintf(mfg_str, sizeof(mfg_str), "%s", mfg);
    else snprintf(mfg_str, sizeof(mfg_str), "unknown (0x%02x)", info.mfg_id);

    char cap_str[16];
    fmt_bytes(info.capacity_bytes, cap_str, sizeof(cap_str));

    char selftest_row[200] = "";
    if (s_sd_selftest_result[0]) {
        snprintf(selftest_row, sizeof(selftest_row),
            "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>",
            i18n_str("storage.sd_selftest_label", "Last self-test"), s_sd_selftest_result);
    }

    off = appendf(buf, cap, off,
        "<div class=\"card wide\" style=\"margin-top:16px\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span><span>%s, %s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">%s</span>"
        "<span>%d-bit @ %d MHz (rated up to %d MHz)</span></div>"
        "%s"
        "<div class=\"toolbar sub\">"
        "<form method=\"POST\" action=\"/sd_selftest_ui\" style=\"display:inline\">"
        "<button type=\"submit\">%s</button></form>"
        "<form method=\"POST\" action=\"/sd_format\" style=\"display:inline\" "
        "onsubmit=\"return confirm('%s')\">"
        "<input type=\"hidden\" name=\"confirm\" value=\"format\">"
        "<button type=\"submit\" class=\"danger\">%s</button></form>"
        "</div>",
        i18n_str("storage.sd_info_title", "microSD card"),
        i18n_str("storage.sd_product", "Product name"), info.name[0] ? info.name : "(blank)",
        i18n_str("storage.sd_manufacturer", "Manufacturer"), mfg_str,
        i18n_str("storage.sd_type", "Type"), sd_type_name(info.capacity_bytes), cap_str,
        i18n_str("storage.sd_bus", "Bus"),
        info.bus_width, info.real_freq_khz / 1000, info.max_freq_khz / 1000,
        selftest_row,
        i18n_str("storage.sd_selftest_button", "Run self-test"),
        i18n_str("storage.sd_format_confirm",
                 "Format the microSD card? This permanently erases EVERYTHING on it — "
                 "recordings, uploads, all of it. This cannot be undone."),
        i18n_str("storage.sd_format_button", "Format card"));
    off = append_hint(buf, cap, off,
        i18n_str("storage.sd_info_hint_lead",
                 "Card identity comes from its CID register; self-test checks read/write "
                 "health and speed."),
        i18n_str("storage.sd_info_hint_detail",
                 "Product name and manufacturer come from the card's own CID register — not a "
                 "marketing name, just whatever the manufacturer programmed there. Type (SDSC/"
                 "SDHC/SDXC) is capacity-based per the SD Association's own tiers. Bus is always "
                 "1-bit here (SPI mode, not native SD 4-bit) — expect a few MB/s even on a fast "
                 "card. Self-test writes, reads back, and verifies a 128KB file, timing both "
                 "directions — SD cards have no portable SMART-style health check, so a card "
                 "that's failing or unusually slow tends to show up here as a mismatch or a low "
                 "throughput number instead."));
    off = appendf(buf, cap, off, "</div>");
    return off;
}

/* Storage file manager -- lists every file in the storage layer(s):
 * recordings, uploaded prompt/clip WAVs, anything else that landed there.
 * No type distinction in storage.c itself -- it's all just files -- so this
 * stays outside the tabs (clip uploads, operator.wav, and recordings all
 * land here together; no single tab owns it).
 *
 * One card (internal flash) normally; a microSD card adds a second, shown
 * first since it's primary for new recordings/uploads once present (see
 * storage.h) -- but the internal-flash card stays visible too, so anything
 * saved before the card was inserted doesn't just vanish from view. Both
 * tables' delete/download/play links work regardless of which card they're
 * in: storage.c's storage_read_open()/storage_delete() search both backends
 * by name, not just whichever is currently primary. */
static int append_storage_section(char *buf, size_t cap, int off)
{
    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    bool sd = storage_sd_present();

    /* The internal file system writes 10-20 times slower after much churn (installs and deletes): seen on two
     * boards, 13 KB/s against 130-190, which made the 1 MB voice pack take 80 s. Timed for free on every big
     * write (storage_write_kbs()); this says so, and offers the cure. */
    if (s_viewer_signed_in)
        off = appendf(buf, cap, off,
            "<div class=\"card wide\"><h2>Back up and restore</h2>"
            "<p>One file with everything stored on the board: clips, greetings, recordings, the voice pack and the "
            "hidden state files (the scavenger hunt's clues). Settings are kept separately and aren't touched by a "
            "reformat. Make a backup before reformatting, and restore it afterwards.</p>"
            "<div class=\"toolbar sub\"><a class=\"button\" href=\"/api/storage_backup\">Download backup</a></div>"
            "<div class=\"toolbar sub\"><input type=\"file\" id=\"bkfile\" accept=\".arbk\"> "
            "<button type=\"button\" onclick=\"bkRestore()\">Restore from backup</button> <span id=\"bkmsg\"></span></div>"
            "<script>function bkRestore(){var f=document.getElementById('bkfile').files[0],m=document.getElementById('bkmsg');"
            "if(!f){m.textContent='Choose a backup file first.';return;}"
            "if(!confirm('Restore '+f.name+'? Files with the same names are replaced.'))return;m.textContent='restoring...';"
            "fetch('/storage_restore',{method:'POST',body:f}).then(function(r){return r.text();}).then(function(t){"
            "m.textContent=t;setTimeout(function(){location.reload();},3000);}).catch(function(e){m.textContent='failed: '+e;});}</script>"
            "<details><summary>Reformat storage</summary>"
            "<p class=\"hint\">Erases every stored clip, greeting and recording and starts the file system empty "
            "(settings, Wi-Fi and the VoIP keys stay; the scavenger hunt and prompt text files are kept). Takes about a "
            "minute, and every phone must be on-hook. Use it when the writes have gone slow (a card appears above when "
            "they have), after downloading a backup. Restore the backup afterwards.</p>"
            "<form method=\"POST\" action=\"/storage_format\" class=\"settings-form\" "
            "onsubmit=\"return confirm('Erase all stored clips and recordings?')\">"
            "<label>Type FORMAT to confirm <input type=\"text\" name=\"confirm\" autocomplete=\"off\" size=\"8\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\">Reformat storage</button></div></form></details></div>");
    if (storage_writes_slow() && s_viewer_signed_in)
        off = appendf(buf, cap, off,
            "<div class=\"card wide\"><h2>Storage is writing slowly</h2>"
            "<p>The last large file went into internal storage at <b>%.0f KB/s</b>; a healthy board does 100 KB/s or more. "
            "Everything still works, but downloads such as the weather voice pack take minutes instead of seconds.</p>"
            "<p><b>Leave the phones on the hook for a minute or two:</b> the board then tidies its storage, and this message "
            "goes away. Nothing is erased.</p>"
            "<p class=\"hint\">If it keeps coming back, reformat the storage. That <b>erases every stored clip, greeting and recording</b>; "
            "settings, Wi-Fi and the VoIP keys stay. It takes about a minute. Press <b>Download backup</b> above first, "
            "then <b>Restore from backup</b> after the reformat: everything comes back, on a fresh file system. "
            "The board's built-in recordings keep playing either way.</p>"
            "<p class=\"hint\">%s</p>"
            "<form method=\"POST\" action=\"/storage_format\" class=\"settings-form\" "
            "onsubmit=\"return confirm('Erase all stored clips and recordings?')\">"
            "<label>Type FORMAT to confirm <input type=\"text\" name=\"confirm\" autocomplete=\"off\" size=\"8\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\">Reformat storage</button></div></form></div>",
            (double)storage_write_kbs(),
            (voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled()) && voip_prov_tts_state() != 0)
                ? "Without a backup, afterwards press <b>Update spoken audio</b> on the Dial Codes tab to have the VoIP server make the "
                  "spoken prompts again, and download the voice pack again on the Clock tab."
                : "Without a backup, afterwards put back the clips you uploaded (the table below shows what you have now), and download "
                  "the voice pack again on the Clock tab. To upload from a computer: "
                  "<code>curl -X POST -H 'Content-Type: audio/wav' --data-binary @clip.wav http://this-board/media/clip.wav</code>, "
                  "or run <code>firmware/bringup/first_setup.py --host this-board --only audio clips</code> to make and "
                  "upload the standard prompts."); 

    /* storage.hint_detail carries its own %s (the board's IP, for the curl
     * example) -- render into its own buffer first, same two-step pattern
     * used elsewhere in this file for a translated string with a
     * placeholder of its own. */
    char storage_hint_detail[700];
    int hd_off = snprintf(storage_hint_detail, sizeof(storage_hint_detail),
        i18n_str("storage.hint_detail",
                 "Upload with <code>curl -X POST --data-binary @file.wav "
                 "http://%s/media/&lt;name&gt;</code> or <code>firmware/bringup/gen_prompt.py"
                 "</code>. <code>operator.wav</code> and <code>clip_*.wav</code> are never "
                 "auto-deleted to make room for recordings — only explicit deletes (below) "
                 "remove them. Prompt/clip uploads always go to internal flash (so pulling the "
                 "card mid-use can't take dial tone or the operator message with it) — only "
                 "211 recordings prefer the card."),
        ip);
    if (sd && (size_t)hd_off < sizeof(storage_hint_detail)) {
        snprintf(storage_hint_detail + hd_off, sizeof(storage_hint_detail) - hd_off, "%s",
            i18n_str("storage.sd_present_hint",
                     " A microSD card is present and takes priority for new recordings — "
                     "internal flash is never evicted to make room on the card, and stays "
                     "listed below in its own section so anything saved before the card was "
                     "inserted is still reachable."));
    }
    off = appendf(buf, cap, off,
        /* An introduction to the file lists below, not a card of its own. */
        "<div id=\"storage\" style=\"grid-column:1/-1;margin-top:8px\">");
    off = append_hint(buf, cap, off,
        i18n_str("storage.hint_lead",
                 "Recordings, uploaded prompt/clip WAVs, anything else."),
        storage_hint_detail);
    off = appendf(buf, cap, off, "</div>");

    /* Configured for SD but nothing's mounted right now -- either a card
     * was never inserted, the last mount attempt failed (bad format, wiring,
     * a failing card), or it was just swapped in and sdcard_hotplug_start()
     * (sdcard.c) hasn't picked it up yet (a couple of seconds on boards with
     * a card-detect pin to watch). append_sdcard_info_card() itself renders
     * nothing at all in this state (sdcard_get_info() needs a mounted
     * card), so without this, a failed/pending mount is silently invisible
     * here -- this is what "show inserted in web UI" actually needed. */
    if (!sd && board_hw_config_get().has_microsd) {
        if (sdcard_needs_format()) {
            /* sdcard_needs_format() means the card talked fine over SPI --
             * this really is a wrong-filesystem problem (exFAT, a
             * multi-partition card like a Raspberry Pi OS image, or blank/
             * corrupted), not wiring -- so offer the thing that actually
             * fixes it instead of a plain retry, which would just fail the
             * same way again. */
            off = appendf(buf, cap, off,
                "<div class=\"card wide\" style=\"margin-top:16px\"><h2>%s</h2>"
                "<p class=\"hint warn-text\">%s</p>"
                "<div class=\"toolbar sub\">"
                "<form method=\"POST\" action=\"/sd_force_format\" style=\"display:inline\" "
                "onsubmit=\"return confirm('%s')\">"
                "<input type=\"hidden\" name=\"confirm\" value=\"format\">"
                "<button type=\"submit\" class=\"danger\">%s</button></form>"
                "</div></div>",
                i18n_str("storage.sd_info_title", "microSD card"),
                i18n_str("storage.sd_wrong_fs_hint",
                         "Card detected and responding fine, but it isn't formatted as a plain "
                         "FAT32 filesystem this board can use — exFAT, a multi-partition card "
                         "(e.g. a Raspberry Pi OS image), or something similar. This isn't a "
                         "wiring problem; reformatting is the fix."),
                i18n_str("storage.sd_force_format_confirm",
                         "Format this microSD card as FAT32? This permanently erases EVERYTHING "
                         "currently on it. This cannot be undone."),
                i18n_str("storage.sd_force_format_button", "Format as FAT32"));
        } else {
            off = appendf(buf, cap, off,
                "<div class=\"card wide\" style=\"margin-top:16px\"><h2>%s</h2>"
                "<p class=\"hint\">%s</p>"
                "<div class=\"toolbar sub\">"
                "<form method=\"POST\" action=\"/sd_selftest_ui\" style=\"display:inline\">"
                "<button type=\"submit\">%s</button></form>"
                "</div></div>",
                i18n_str("storage.sd_info_title", "microSD card"),
                i18n_str("storage.sd_not_mounted_hint",
                         "Configured for a microSD card, but none is currently mounted. If a "
                         "card is inserted, this usually means the last mount attempt failed "
                         "(wiring, or a failing card — check the activity/boot log for the "
                         "exact error), or it was just inserted and hasn't been picked up yet — "
                         "rechecked automatically every couple of seconds. Reload this page in a "
                         "moment, or force an immediate retry below."),
                i18n_str("storage.sd_retry_button", "Retry mount"));
        }
    }

    if (sd) {
        off = append_sdcard_info_card(buf, cap, off);
        storage_entry_t *sd_entries = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
        size_t sd_n = sd_entries ? storage_list_sd(sd_entries, STORAGE_LIST_MAX) : 0;
        char su[16], sc[16];
        off = appendf(buf, cap, off,
            "<div class=\"card wide\" style=\"margin-top:16px\"><h2>microSD (%u %s)</h2>"
            "<p class=\"hint\">%s / %s %s. %s</p>",
            (unsigned)sd_n, sd_n == 1 ? i18n_str("storage.file", "file") : i18n_str("storage.files", "files"),
            fmt_bytes(storage_used_bytes_sd(), su, sizeof(su)),
            fmt_bytes(storage_cap_bytes_sd(), sc, sizeof(sc)),
            i18n_str("storage.used", "used"),
            i18n_str("storage.sd_new_here", "New recordings and uploads go here."));
        off = append_storage_table(buf, cap, off, sd_entries, sd_n, NULL, false, "/settings?tab=storage");
        free(sd_entries);
        off = appendf(buf, cap, off, "</div>");
    }

    storage_entry_t *in_entries = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
    size_t in_n = in_entries ? storage_list_internal(in_entries, STORAGE_LIST_MAX) : 0;
    char isu[16], isc[16];
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" style=\"margin-top:16px\"><h2>%s (%u %s)</h2>"
        "<p class=\"hint\">%s / %s %s.%s</p>",
        sd ? i18n_str("storage.internal_flash", "Internal flash") : i18n_str("storage.title", "Storage files"),
        (unsigned)in_n, in_n == 1 ? i18n_str("storage.file", "file") : i18n_str("storage.files", "files"),
        fmt_bytes(storage_used_bytes_internal(), isu, sizeof(isu)),
        fmt_bytes(storage_cap_bytes_internal(), isc, sizeof(isc)),
        i18n_str("storage.used", "used"),
        sd ? "" : i18n_str("storage.capped_hint",
                 " When it's full, the oldest recording is removed to make room; uploaded "
                 "clips never are."));
    off = append_storage_table(buf, cap, off, in_entries, in_n, NULL, false, "/settings?tab=storage");
    free(in_entries);
    off = appendf(buf, cap, off, "</div>");

    return off;
}

static int append_payphone_tab(char *buf, size_t cap, int off, const char *sub);   /* with its handlers, below */
static int append_coin_capture_card(char *buf, size_t cap, int off);

#include "webui_games.inc"

static esp_err_t settings_page_handler(httpd_req_t *req)
{
    s_viewer_signed_in = request_signed_in(req);
    char tab[16] = "general", sub[12] = "settings";
    char checked[8] = "", result[8] = "";
    char created[8] = "", createresult[16] = "";
    char query[144];
    s_storage_open[0] = '\0';
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "tab", tab, sizeof(tab));
        httpd_query_key_value(query, "sub", sub, sizeof(sub));
        httpd_query_key_value(query, "open", s_storage_open, sizeof(s_storage_open));
        httpd_query_key_value(query, "checked", checked, sizeof(checked));
        httpd_query_key_value(query, "result", result, sizeof(result));
        httpd_query_key_value(query, "created", created, sizeof(created));
        httpd_query_key_value(query, "createresult", createresult, sizeof(createresult));
    }
    /* checked/result/created/createresult land directly in the VOIP tab's
     * HTML (no escaping) -- this GET's query string is otherwise
     * attacker-controlled input (unlike the values the POST handlers above
     * generate for their own redirects), so validate defensively here too
     * rather than trusting the redirect that normally produces them. */
    {
        size_t clen = strlen(checked);
        bool cok = clen >= 2 && clen <= 6;
        for (size_t i = 0; cok && i < clen; i++) cok = checked[i] >= '0' && checked[i] <= '9';
        if (!cok) checked[0] = '\0';
        if (strcmp(result, "free") != 0 && strcmp(result, "taken") != 0 && strcmp(result, "unknown") != 0) {
            result[0] = '\0';
        }
        if (!checked[0] || !result[0]) { checked[0] = '\0'; result[0] = '\0'; }

        size_t dlen = strlen(created);
        bool dok = dlen >= 2 && dlen <= 6;
        for (size_t i = 0; dok && i < dlen; i++) dok = created[i] >= '0' && created[i] <= '9';
        if (!dok) created[0] = '\0';
        if (strcmp(createresult, "ok") != 0 && strcmp(createresult, "exists") != 0 &&
            strcmp(createresult, "needsreload") != 0 && strcmp(createresult, "failed") != 0) {
            createresult[0] = '\0';
        }
        if (!created[0] || !createresult[0]) { created[0] = '\0'; createresult[0] = '\0'; }
    }
    /* Old bookmarks/links to tabs folded into a bigger one during the
     * Settings cleanup -- send them to the tab that now has that content,
     * not back to General (the unknown-tab fallback below). ("storage" is
     * its own tab again -- see SETTINGS_TABS's comment -- so it needs no
     * alias here anymore.) */
    if (strcmp(tab, "operator") == 0 || strcmp(tab, "record") == 0) {
        strncpy(tab, "dialcodes", sizeof(tab) - 1);
    }

    bool known_tab = false;
    for (size_t i = 0; i < SETTINGS_TABS_N; i++) {
        if (strcmp(SETTINGS_TABS[i].id, tab) == 0) { known_tab = true; break; }
    }
    if (!known_tab) strncpy(tab, "general", sizeof(tab));

    dialplan_entry_info_t entries[40];
    size_t n = dialplan_list(entries, 40);

    /* Streamed (page_stream_begin()), so no per-tab size estimate and no
     * re-render on overflow: the page used to need up to ~50 KB in one piece. */
    char *buf = malloc(PAGE_CHUNK);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    size_t cap = PAGE_VIRTUAL_CAP;   /* streamed: see page_stream_begin() */
    page_stream_t ps;
    httpd_resp_set_type(req, "text/html");
    page_stream_begin(&ps, req, buf);
    int off = 0;
    off = append_page_head(buf, cap, 0, i18n_str("nav.settings", "Settings"), "/settings", false);
    off = appendf(buf, cap, off,
        "</header><main class=\"settings-main with-side\">");
    off = append_settings_tabs(buf, cap, off, tab);
    if (!s_viewer_signed_in) {
        off = appendf(buf, cap, off,
            "<div class=\"hazard-banner\">&#128274; This board has a web password: "
            "<a href=\"/login?then=/settings%%3Ftab%%3D%s\">sign in</a> to change settings.</div>",
            tab);
    }
    off = appendf(buf, cap, off,
        "<script>%s</script><div class=\"cards\">", FEATURE_TOGGLE_JS);

    if (strcmp(tab, "general") == 0) off = append_general_tab(buf, cap, off);
    else if (strcmp(tab, "phone") == 0) off = append_phone_settings_tab(buf, cap, off);
    /* Dial Codes & Prompts: the editable clip table, plus Operator help and
     * Record-message -- each just one card (prompt text + audio upload),
     * structurally the same thing as a Dial Codes row -- stacked below it.
     * Used to be three separate tabs. */
    else if (strcmp(tab, "dialcodes") == 0) {
        off = append_dialcodes_tab(buf, cap, off);
        off = append_operator_tab(buf, cap, off, entries, n);
        off = append_wrong_number_card(buf, cap, off);
        off = append_record_tab(buf, cap, off, entries, n);
        off = append_spare_outputs_card(buf, cap, off, true);
        off = append_pin_actions_card(buf, cap, off);
    }
    else if (strcmp(tab, "clock") == 0) {
        off = append_timer_tab(buf, cap, off, entries, n);
        off = append_time_card(buf, cap, off, entries, n);
        off = append_alarm_tab(buf, cap, off, entries, n);
        off = append_weather_card(buf, cap, off);
    }
    else if (strcmp(tab, "games") == 0) off = append_games_tab(buf, cap, off);
    else if (strcmp(tab, "hunt") == 0) off = append_hunt_tab(buf, cap, off);
    else if (strcmp(tab, "home") == 0) {
        off = append_feature_bar(buf, cap, off, "Home Assistant", ha_feature_on(), "/ha_enable",
            "Tells Home Assistant about pickups, hang-ups, dial codes and rings, over MQTT "
            "and/or a webhook, and lets it ring a phone. Turning it off stops both; everything "
            "below is kept.");
        off = append_mqtt_card(buf, cap, off);
        off = append_webhook_card(buf, cap, off);
        off = append_ha_codes_card(buf, cap, off);
        off = append_ha_other_systems_card(buf, cap, off);
    }
    else if (strcmp(tab, "osc") == 0) {
        off = append_feature_bar(buf, cap, off, "OSC", osc_get().enabled, "/osc",
            "Open Sound Control, for show and music software such as TouchDesigner, Max, QLab "
            "or a lighting desk: the board sends pickups, hang-ups, dial codes and rings as OSC "
            "messages over the network and, if you allow it, takes a few commands back. Off, it "
            "uses no memory. Turning it off keeps the settings below.");
        off = append_osc_cards(buf, cap, off);
    }
    else if (strcmp(tab, "voip") == 0) off = append_voip_tab(buf, cap, off, checked, result, created, createresult);
    else if (strcmp(tab, "bluetooth") == 0) off = append_bluetooth_tab(buf, cap, off);
    else if (strcmp(tab, "payphone") == 0) off = append_payphone_tab(buf, cap, off, sub);
    else if (strcmp(tab, "diag") == 0) off = append_diag_tab(buf, cap, off);
    /* Storage: the full SD+internal file manager, kept separate from
     * Hardware -- see SETTINGS_TABS's comment for why (its per-file
     * WAV-duration parsing is the slowest single thing in Settings, and
     * bundling it with anything else means paying that cost on every visit
     * to the other tab too). */
    else if (strcmp(tab, "storage") == 0) off = append_storage_section(buf, cap, off);
    /* Hardware: stats + the SMD line2/microSD config card -- everything
     * else that landed here (Answering Machine, Speaker, Echo, idle-power)
     * is cheap NVS-backed config, not file I/O. */
    else {
        off = append_hardware_tab(buf, cap, off);   /* Hardware, Low-power idle, Firmware: row 1 */
        off = append_restarts_card(buf, cap, off);  /* row 2: Restarts and Reset */
        off = append_reset_card(buf, cap, off);
        off = append_memory_map_card(buf, cap, off); /* wide, last */
    }

    off = appendf(buf, cap, off, "</div>" /* .cards */);
    off = append_settings_end(buf, cap, off);
    off = appendf(buf, cap, off, "</main></body></html>");
    page_stream_end(&ps);
    free(buf);
    return ESP_OK;
}

/* POST /mode_set/<code>[/<line>] -- web-UI equivalent of dialing a 9xx mode
 * code, routed through the same TABLE dialplan_feed() matches against (see
 * dialplan_set_mode_by_code()) so the buttons can't drift from what dialing
 * the code actually does. No current mode is per-line, so <line> is unused,
 * but the URL shape stays in case one ever is. */
static esp_err_t mode_set_handler(httpd_req_t *req)
{
    const char *prefix = "/mode_set/";
    const char *rest = req->uri + strlen(prefix);
    char code[8] = {0};
    int line = -1;

    const char *slash = strchr(rest, '/');
    if (slash) {
        size_t clen = (size_t)(slash - rest);
        if (clen >= sizeof(code)) clen = sizeof(code) - 1;
        memcpy(code, rest, clen);
        code[clen] = '\0';
        line = atoi(slash + 1);
    } else {
        strncpy(code, rest, sizeof(code) - 1);
    }

    if (!dialplan_set_mode_by_code(code, line)) {
        ESP_LOGW(TAG, "mode_set: unknown or non-mode code '%s'", code);
    }

    return redirect_to(req, "/settings");
}

/* Minimal application/x-www-form-urlencoded decoder -- '+' and %XX only.
 * Good enough for the couple of short text fields this UI posts (WiFi
 * SSID/password); not a general MIME parser. */
static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '+') { *o++ = ' '; s++; }
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

/* The file name in a /media/<name> or /media_delete/<name> request path:
 * stops at any query string and decodes %XX escapes (but not '+', which is
 * literal in a path). False if it's missing or too long. */
static bool media_name_from_uri(const char *uri, const char *prefix, char *out, size_t outsz)
{
    size_t pl = strlen(prefix);
    if (strncmp(uri, prefix, pl) != 0) return false;
    const char *p = uri + pl;
    size_t o = 0;
    while (*p && *p != '?' && o + 1 < outsz) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            out[o++] = (char)strtol(hex, NULL, 16);
            p += 3;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return o > 0 && (*p == '\0' || *p == '?');
}

static bool form_field(const char *body, const char *key, char *out, size_t out_len)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            /* Decode while copying, so out_len limits the decoded value:
             * truncating the encoded form first cut long values short
             * (each %XX escape is three characters for one), e.g. a WiFi
             * password with several symbols in it. */
            const char *end = strchr(p, '&');
            if (!end) end = p + strlen(p);
            size_t o = 0;
            while (p < end && o + 1 < out_len) {
                if (*p == '+') {
                    out[o++] = ' ';
                    p++;
                } else if (*p == '%' && end - p >= 3 &&
                           isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                    char hex[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hex, NULL, 16);
                    p += 3;
                } else {
                    out[o++] = *p++;
                }
            }
            out[o] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

/* GET /api/wifi_scan -- nearby SSIDs for the setup/settings forms' dropdown,
 * as {"networks":[{"ssid":"...","rssi":-42,"secured":true}, ...]}. Works
 * during provisioning too (the setup AP runs AP+STA so scanning still
 * works -- see wifi_scan()'s doc comment). A failed scan reports an empty
 * list plus "error":true rather than an HTTP error, so the page's JS can
 * just fall back to manual entry. */
#define WIFI_SCAN_MAX 24

static void redirect_to_referer_or(httpd_req_t *req, const char *fallback);

/* ---- Wi-Fi history: GET /api/wifi_history[?csv=1], POST /wifi_history ----
 * The recorder lives in components/wifi (off by default). JSON entries are [seconds since boot,
 * channel, value, access point]: channel 0 = a sample while not connected, 255 = a disconnect (value is the
 * reason code), 254 = a reconnect; otherwise a sample (value is the signal in dBm). */
static esp_err_t wifi_history_get_handler(httpd_req_t *req)
{
    char q[32] = {0};
    bool csv = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "csv") != NULL;
    uint32_t now_up = (uint32_t)(esp_timer_get_time() / 1000000);
    time_t now = time(NULL);
    long epoch = now > 1600000000 ? (long)now : 0;
    char line[160];
    if (csv) {
        httpd_resp_set_type(req, "text/csv");
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"wifi_history.csv\"");
        httpd_resp_sendstr_chunk(req, "time,event,signal_dbm_or_reason,channel,access_point\n");
    } else {
        httpd_resp_set_type(req, "application/json");
        snprintf(line, sizeof(line), "{\"on\":%s,\"now_up\":%u,\"now_epoch\":%ld,\"interval\":%d,\"e\":[",
                 wifi_history_enabled() ? "true" : "false", (unsigned)now_up, epoch, WIFI_HIST_INTERVAL_S);
        httpd_resp_sendstr_chunk(req, line);
    }
    wifi_hist_entry_t b[24];
    size_t start = 0, n;
    bool first = true;
    while ((n = wifi_history_read(start, b, 24)) > 0) {
        char out[24 * 64];
        int o = 0;
        for (size_t i = 0; i < n; i++) {
            const wifi_hist_entry_t *e = &b[i];
            if (csv) {
                char tm[32] = "";
                if (epoch) {
                    time_t t = (time_t)(epoch - (long)now_up + (long)e->t_s);
                    struct tm lt;
                    if (!localtime_r(&t, &lt) || strftime(tm, sizeof(tm), "%Y-%m-%d %H:%M:%S", &lt) == 0)
                        snprintf(tm, sizeof(tm), "up %us", (unsigned)e->t_s);
                } else {
                    snprintf(tm, sizeof(tm), "up %us", (unsigned)e->t_s);
                }
                const char *ev = e->ch == WIFI_HIST_CH_DISCONNECT ? "disconnect" : e->ch == WIFI_HIST_CH_CONNECT ? "connect"
                               : e->ch == WIFI_HIST_CH_DOWN ? "down" : "sample";
                int v = e->ch == WIFI_HIST_CH_DISCONNECT ? (int)(uint8_t)e->a : (int)e->a;
                o = appendf(out, sizeof(out), o, "%s,%s,%d,%u,%04x\n", tm, ev, v,
                            (e->ch == WIFI_HIST_CH_DISCONNECT || e->ch == WIFI_HIST_CH_CONNECT || e->ch == WIFI_HIST_CH_DOWN) ? 0u : e->ch,
                            e->bssid);
            } else {
                int v = e->ch == WIFI_HIST_CH_DISCONNECT ? (int)(uint8_t)e->a : (int)e->a;
                o = appendf(out, sizeof(out), o, "%s[%u,%u,%d,%u]", first ? "" : ",",
                            (unsigned)e->t_s, e->ch, v, e->bssid);
                first = false;
            }
        }
        httpd_resp_send_chunk(req, out, clamp_send_len(o, sizeof(out)));
        start += n;
    }
    if (!csv) httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t send_reboot_page(httpd_req_t *req, const char *title, const char *body_html, bool reboot);
static esp_err_t send_restart_page(httpd_req_t *req, const char *title, const char *body_html,
                                   const char *back, int expect_s, bool spawn_reboot);

static esp_err_t wifi_radio_post_handler(httpd_req_t *req)
{
    char body[96], bw[8] = {0}, ax[8] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "bw20", bw, sizeof(bw));
    form_field(body, "no_ax", ax, sizeof(ax));
    wifi_radio_opts_set(bw[0] == '1', ax[0] == '1');
    return send_restart_page(req, "Saved - restarting",
        "<p>The board restarts to apply the Wi-Fi options. This page goes back to Diagnostics "
        "when it's up again.</p>", "/settings?tab=diag", 25, true);
}

static esp_err_t wifi_history_post_handler(httpd_req_t *req)
{
    char body[96];
    READ_FORM_OR_RETURN(req, body);
    char clear[8] = {0}, on[8] = {0}, set[8] = {0};
    form_field(body, "clear", clear, sizeof(clear));
    form_field(body, "set", set, sizeof(set));
    form_field(body, "on", on, sizeof(on));
    if (clear[0] == '1') wifi_history_clear();
    else if (set[0] == '1') wifi_history_set(on[0] == '1');
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

/* ---- Network speed test: GET /api/ping_test ----
 * Pings the router (the station's gateway) five times from the board and reports the times, so a slow
 * link (a weak signal, a Wi-Fi extender in the way) shows as numbers instead of "pages feel slow".
 * Takes about 2 s; answers with the figures and a verdict. One test at a time. */
typedef struct {
    SemaphoreHandle_t done;
    uint32_t sent, got, min_ms, max_ms, sum_ms;
} ping_run_t;

static void ping_on_success(esp_ping_handle_t h, void *arg)
{
    ping_run_t *r = arg;
    uint32_t t = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &t, sizeof(t));
    r->got++;
    r->sum_ms += t;
    if (r->got == 1 || t < r->min_ms) r->min_ms = t;
    if (t > r->max_ms) r->max_ms = t;
}
static void ping_on_timeout(esp_ping_handle_t h, void *arg) { (void)h; (void)arg; }
static void ping_on_end(esp_ping_handle_t h, void *arg)
{
    ping_run_t *r = arg;
    esp_ping_get_profile(h, ESP_PING_PROF_REQUEST, &r->sent, sizeof(r->sent));
    xSemaphoreGive(r->done);
}

static esp_err_t ping_test_handler(httpd_req_t *req)
{
    static bool busy;
    cJSON *root = cJSON_CreateObject();
    esp_netif_ip_info_t ip = {0};
    if (busy) {
        cJSON_AddStringToObject(root, "error", "A test is already running.");
    } else if (!net_ip_info(&ip) || ip.gw.addr == 0) {
        cJSON_AddStringToObject(root, "error", "Not connected to a Wi-Fi network (no router to ping).");
    } else {
        busy = true;
        ping_run_t run = { .done = xSemaphoreCreateBinary() };
        esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
        cfg.count = 5;
        cfg.interval_ms = 300;
        cfg.timeout_ms = 1000;
        cfg.task_stack_size = 3072;
        ip_addr_t target = {0};
        target.type = IPADDR_TYPE_V4;
        target.u_addr.ip4.addr = ip.gw.addr;
        cfg.target_addr = target;
        esp_ping_callbacks_t cbs = { .cb_args = &run, .on_ping_success = ping_on_success,
                                     .on_ping_timeout = ping_on_timeout, .on_ping_end = ping_on_end };
        esp_ping_handle_t h = NULL;
        if (!run.done || esp_ping_new_session(&cfg, &cbs, &h) != ESP_OK || esp_ping_start(h) != ESP_OK) {
            cJSON_AddStringToObject(root, "error", "Couldn't start the test (out of memory?).");
            if (h) esp_ping_delete_session(h);
        } else {
            bool finished = xSemaphoreTake(run.done, pdMS_TO_TICKS(9000)) == pdTRUE;
            esp_ping_stop(h);
            esp_ping_delete_session(h);
            if (!finished) run.sent = 5;
            char gw[16];
            snprintf(gw, sizeof(gw), IPSTR, IP2STR(&ip.gw));
            uint32_t avg = run.got ? run.sum_ms / run.got : 0;
            int lost = (int)run.sent - (int)run.got;
            if (lost < 0) lost = 0;
            /* Good: nothing lost and quick. Slow: anything else under half lost.
             * Bad: half or more lost, or very slow. */
            const char *verdict = (lost == 0 && avg <= 30 && run.max_ms <= 100) ? "good"
                                : (run.got >= 3 && avg <= 150) ? "slow" : "bad";
            cJSON_AddStringToObject(root, "router", gw);
            cJSON_AddNumberToObject(root, "sent", run.sent);
            cJSON_AddNumberToObject(root, "received", run.got);
            cJSON_AddNumberToObject(root, "lost", lost);
            cJSON_AddNumberToObject(root, "min_ms", run.got ? run.min_ms : 0);
            cJSON_AddNumberToObject(root, "avg_ms", avg);
            cJSON_AddNumberToObject(root, "max_ms", run.max_ms);
            cJSON_AddNumberToObject(root, "rssi", wifi_rssi());
            cJSON_AddStringToObject(root, "verdict", verdict);
        }
        if (run.done) vSemaphoreDelete(run.done);
        busy = false;
    }
    char *text = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "{\"error\":\"out of memory\"}");
    cJSON_Delete(root);
    free(text);
    return ESP_OK;
}

static esp_err_t wifi_scan_json_handler(httpd_req_t *req)
{
    wifi_scan_result_t results[WIFI_SCAN_MAX];
    int64_t t0 = esp_timer_get_time();
    int n = wifi_scan(results, WIFI_SCAN_MAX);
    ESP_LOGI(TAG, "/api/wifi_scan: %d network(s) in %d ms%s", n,
             (int)((esp_timer_get_time() - t0) / 1000),
             wifi_is_provisioning() ? " (setup AP up)" : "");

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", results[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", results[i].rssi);
        cJSON_AddBoolToObject(item, "secured", results[i].secured);
        cJSON_AddItemToArray(arr, item);
    }
    if (n < 0) cJSON_AddBoolToObject(root, "error", true);

    char *text = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "{\"networks\":[]}");
    cJSON_Delete(root);
    free(text);
    return ESP_OK;
}

/* POST /wifi_set -- form body ssid=...&password=.... Blank password means
 * an open network (matches do_connect()'s own authmode choice in wifi.c),
 * not "keep the old one". */
/* Fits every field at full length fully %XX-encoded (3 bytes per char):
 * SSID 32 + password 64 + board name 31, plus the language and field names. */
#define WIFI_FORM_MAX_BODY 768

static esp_err_t wifi_set_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    /* Longer than Wi-Fi allows (32 and 64), so one that's too long is refused below, not cut short and saved. */
    char ssid[40] = {0}, pass[72] = {0};
    form_field(body, "ssid", ssid, sizeof(ssid));
    form_field(body, "password", pass, sizeof(pass));
    if (strlen(ssid) > 32 || strlen(pass) > 64) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "A network name is up to 32 characters and a password up to 64.");
        return ESP_OK;
    }

    /* The setup page also offers a language, so the rest of first-run setup
     * is in the owner's language. Absent on the normal settings form, where
     * language has its own control -- so only set it when actually sent. */
    {
        char lang[8] = {0};
        form_field(body, "lang", lang, sizeof(lang));
        if (lang[0]) board_language_set(lang);
    }

    /* Optional board name from the setup page -- see wifi_setup_page()'s
     * comment on this field. Applied before the confirmation page below
     * reads the current name, so it reflects whatever was actually chosen
     * (typed name, or "phone" if left blank) rather than
     * needing a second reboot to catch up. Absent on the normal Settings
     * WiFi form, which has its own Board name field already -- so, like
     * lang above, only act on it when it was actually sent. */
    {
        char name[32] = {0};
        form_field(body, "name", name, sizeof(name));
        if (name[0]) {
            esp_err_t nerr = board_name_set(name);
            if (nerr != ESP_OK) ESP_LOGW(TAG, "wifi setup: board_name_set failed: %s",
                                         esp_err_to_name(nerr));
        }
    }

    if (!ssid[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
        return ESP_OK;
    }

    if (wifi_is_provisioning()) {
        /* From the setup AP: we're not on the target network, so save the
         * creds and reboot into station mode rather than trying to connect
         * live (which would drop the AP the phone is still using). */
        esp_err_t err = wifi_save_credentials(ssid, pass);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "wifi_save_credentials failed: %s", esp_err_to_name(err));
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        /* Name the actual address it'll try, rather than a vague "its .local
         * name" -- the no-instructions gap this used to leave was confusing
         * on first setup, before a board name is even chosen. Still hedge:
         * wifi_apply_hostname() bumps this to <host>1.local etc. if another
         * board already answers for it, and .local resolution itself isn't
         * fully reliable on every OS/router/network even when nothing's
         * wrong -- give the router's client list as a same-weight fallback,
         * not a last resort, and say what to actually look for there
         * (wifi_init() now sets this same name as the DHCP hostname, so it's
         * not just a MAC address in that list). */
        char host[64];
        board_hostname(host, sizeof(host));

        static const char *const tmpl =
            "<!doctype html><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
            "<link rel=\"icon\" href=\"/favicon.ico?v=2\" sizes=\"any\">"
            "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/static/favicon.svg?v=2\">"
            "<link rel=\"stylesheet\" href=\"/static/style.css\">"
            "<main class=\"auth-page\"><div class=\"auth-card\" "
            "style=\"max-width:480px;border-left:6px solid var(--accent)\">"
            "<h1>Saved \xe2\x80\x94 connecting\xe2\x80\xa6</h1>"
            "<p>The phone is rebooting to join your network. Reconnect your phone/laptop "
            "to your normal WiFi (this setup network will disappear), then go to:</p>"
            "<p style=\"font-size:40px;font-weight:700;text-align:center;margin:24px 0;"
            "color:var(--accent);word-break:break-all\">%s.local</p>"
            "<p class=\"hint\">Takes a few seconds. Didn't load within a minute? "
            ".local addresses don't work reliably on every network -- open your WiFi "
            "router's admin page and look for <code>%s</code> in its device list instead "
            "(or <code>%s1</code>, <code>%s2</code> etc. if another board already answered "
            "to that name) and open its IP address directly. This works every time, .local "
            "or not -- worth trying first if you have more than one of these boards. Rename "
            "this board once you're in, under Settings \xe2\x86\x92 General, so it stays "
            "easy to tell apart from any others.</p></div></main>";
        /* Measured, not guessed -- a hand-picked buffer size for a page like
         * this silently truncated the WiFi setup page once already (the
         * missing bytes were the <script> at the end -- see that page's own
         * comment). host can be up to 63 bytes and appears 4 times. */
        int plen = snprintf(NULL, 0, tmpl, host, host, host, host);
        char *page = (plen > 0) ? malloc((size_t)plen + 1) : NULL;
        if (!page) { httpd_resp_send_500(req); return ESP_FAIL; }
        snprintf(page, (size_t)plen + 1, tmpl, host, host, host, host);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req, page);
        free(page);
        xTaskCreate(reboot_task, "reboot", 2048, NULL, tskIDLE_PRIORITY + 1, NULL);
        return ESP_OK;
    }

    esp_err_t err = wifi_set_credentials(ssid, pass);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi_set_credentials failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            err == ESP_ERR_INVALID_ARG ? "A network name is up to 32 characters and a password up to 64."
                                                       : "Couldn't save the network.");
        return ESP_OK;
    }

    return redirect_to(req, "/settings");
}

/* 303-redirects back to whichever page submitted this form (the Referer
 * header) if one was sent, else `fallback`. Several settings forms now
 * appear on more than one page -- e.g. board name and hardware type appear
 * both on their normal Settings tab AND on the Status page's first-boot
 * banner (append_first_boot_banner()) -- so a fixed redirect target would
 * always bounce back to Settings, forcing a trip back to Status to fill in
 * whichever field wasn't done yet. `fallback` only matters for direct
 * API-style POSTs with no Referer at all (e.g. a script), not real browser
 * form submissions. */
static void redirect_to_referer_or(httpd_req_t *req, const char *fallback)
{
    char referer[128];
    httpd_resp_set_status(req, "303 See Other");
    if (httpd_req_get_hdr_value_str(req, "Referer", referer, sizeof(referer)) == ESP_OK) {
        httpd_resp_set_hdr(req, "Location", referer);
    } else {
        httpd_resp_set_hdr(req, "Location", fallback);
    }
    httpd_resp_send(req, NULL, 0);
}

/* Shared by /wifi_reprovision and /factory_reset: a short confirmation page,
 * then reboot once the response has flushed (reboot_task, above). */
static esp_err_t send_reboot_page(httpd_req_t *req, const char *title, const char *body_html, bool reboot)
{
    char page[900];
    snprintf(page, sizeof(page),
        "<!doctype html><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<link rel=\"icon\" href=\"/favicon.ico?v=2\" sizes=\"any\">"
        "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/static/favicon.svg?v=2\">"
        "<link rel=\"stylesheet\" href=\"/static/style.css\">"
        "<main class=\"auth-page\"><div class=\"auth-card\">"
        "<h1>%s</h1>%s</div></main>",
        title, body_html);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, page);
    if (reboot) xTaskCreate(reboot_task, "reboot", 2048, NULL, tskIDLE_PRIORITY + 1, NULL);
    return ESP_OK;
}

/* A page for a restart the board comes back from at the same address: a bar
 * that fills over the usual restart time (expect_s), then waits until the board
 * answers as freshly started (/api/status uptime) before going to `back`, so a
 * page never looks usable while the board is still down. spawn_reboot starts
 * the restart once the page has gone out; pass false if the caller restarts. */
static esp_err_t send_restart_page(httpd_req_t *req, const char *title, const char *body_html,
                                   const char *back, int expect_s, bool spawn_reboot)
{
    static const char tmpl[] =
        "<!doctype html><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<link rel=\"icon\" href=\"/favicon.ico?v=2\" sizes=\"any\">"
        "<link rel=\"stylesheet\" href=\"/static/style.css\">"
        "<title>Restarting</title>"
        "<main class=\"auth-page\"><div class=\"auth-card\"><h1>%s</h1>%s"
        "<div class=\"progress-bar\" style=\"margin-top:14px\"><div class=\"progress-fill\" id=\"rpf\"></div></div>"
        "<div class=\"progress-label\" id=\"rpl\">Restarting...</div></div></main>"
        "<script>(function(){var E=%d,B='%s',t0=Date.now(),done=false,"
        "f=document.getElementById('rpf'),l=document.getElementById('rpl');"
        "function el(){return(Date.now()-t0)/1000;}"
        "var a=setInterval(function(){var s=el();f.style.width=Math.min(95,s/E*95)+'%%';"
        "l.textContent=s<E?'Restarting... about '+Math.max(1,Math.round(E-s))+' s':"
        "s<E*4?'Taking a little longer than usual...':"
        "'Still not back after '+Math.round(s/60)+' minutes. Check the board, or reload this page.';},500);"
        "function poll(){if(done)return;var c=new AbortController();setTimeout(function(){c.abort();},3000);"
        "fetch('/api/status',{cache:'no-store',signal:c.signal}).then(function(r){return r.json();})"
        ".then(function(s){if(s.uptime_s<el()+15){done=true;clearInterval(a);f.style.width='100%%';"
        "l.textContent='Back up. Loading...';setTimeout(function(){location.replace(B);},800);}"
        "else setTimeout(poll,2000);}).catch(function(){setTimeout(poll,2000);});}"
        "setTimeout(poll,4000);})();</script>";
    size_t cap = sizeof(tmpl) + strlen(title) + strlen(body_html) + strlen(back) + 16;
    char *page = malloc(cap);
    if (!page) {
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req, "<!doctype html><p>Restarting. Reload this page in a minute.</p>");
    } else {
        snprintf(page, cap, tmpl, title, body_html, expect_s, back);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req, page);
        free(page);
    }
    if (spawn_reboot) xTaskCreate(reboot_task, "reboot", 2048, NULL, tskIDLE_PRIORITY + 1, NULL);
    return ESP_OK;
}

/* POST /wifi_reprovision ("Reset WiFi") -- forgets every saved WiFi network
 * and reboots into the setup AP; clear_name=1 also resets the board name to
 * "phone" (handing a board to someone). Everything else stays. The name is
 * cleared before reading the setup AP's name, which is derived from it. */
static esp_err_t wifi_reprovision_handler(httpd_req_t *req)
{
    char body[64] = "", clear_name[4] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
        form_field(body, "clear_name", clear_name, sizeof(clear_name));
    }
    bool forget_name = clear_name[0] == '1';
    ESP_LOGW(TAG, "web UI: reset WiFi%s", forget_name ? " + board name" : "");
    esp_err_t err = wifi_clear_credentials();
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi_clear_credentials failed: %s", esp_err_to_name(err));
    if (forget_name) {
        err = board_name_clear();
        if (err != ESP_OK) ESP_LOGW(TAG, "board_name_clear failed: %s", esp_err_to_name(err));
    }
    char ap[33], ap_esc[100], body_html[420];
    wifi_setup_ap_name(ap, sizeof(ap));
    html_escape(ap, ap_esc, sizeof(ap_esc));
    snprintf(body_html, sizeof(body_html),
        "<p class=\"hint\">WiFi networks are cleared%s; everything else is kept. In a few "
        "seconds it broadcasts the <code>%s</code> setup network. Join it and enter a WiFi "
        "network%s.</p>",
        forget_name ? ", and the board name is back to <code>phone</code>" : "", ap_esc,
        forget_name ? " -- or unplug it now to hand it to someone" : "");
    return send_reboot_page(req, "WiFi reset \xe2\x80\x94 rebooting\xe2\x80\xa6", body_html, true);
}

/* POST /factory_reset -- erases the ENTIRE NVS partition (WiFi, board
 * name/hw config, dial codes, prompts, VoIP, idle-power, log level -- every
 * setting this firmware persists) and reboots to a genuinely out-of-box
 * state. Deliberately does NOT touch uploaded audio or recordings -- those
 * live as files on internal flash/SPIFFS or microSD, not NVS settings; clear
 * those individually from Settings -> Storage first if handing the board to
 * someone else. */
static esp_err_t factory_reset_handler(httpd_req_t *req)
{
    if (!destructive_confirmed(req, "reset")) return ESP_OK;
    ESP_LOGW(TAG, "web UI: factory reset requested -- erasing all settings");
    prompts_reset();   /* the prompt texts are a file, not NVS */
    esp_err_t err = nvs_flash_erase();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(err));
    }
    /* NVS is erased, so this is now the brand-new-board name with the real
     * XXXX -- exactly what will come up after the reboot. */
    char ap[33], body[400];
    wifi_setup_ap_name(ap, sizeof(ap));
    snprintf(body, sizeof(body),
        "<p class=\"hint\">All settings are erased -- WiFi, board name, dial codes, VoIP, "
        "everything. Uploaded audio and recordings are untouched. In a few seconds, look "
        "for the <code>%s</code> setup network.</p>", ap);
    return send_reboot_page(req, "Factory reset \xe2\x80\x94 rebooting\xe2\x80\xa6", body, true);
}

/* POST /board_name -- form body name=.... Persists the name (board_name_set)
 * and re-pushes it to mDNS live (wifi_apply_hostname) so the <name>.local
 * address updates without a reboot. */
static esp_err_t board_name_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char name[32] = {0};
    form_field(body, "name", name, sizeof(name));
    if (!name[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name required");
        return ESP_OK;
    }
    if (board_name_set(name) == ESP_OK) {
        wifi_apply_hostname();
    }

    /* Also appears on the Status page's first-boot banner
     * (append_first_boot_banner()), not just Settings -> General -- bounce
     * back to wherever it was actually submitted from, so confirming this
     * from the banner returns to Status (where the hardware-type field
     * might still be waiting) instead of yanking to Settings. */
    redirect_to_referer_or(req, "/settings?tab=general");
    return ESP_OK;
}

/* POST /language_set -- form body lang=.... Config-time only: no dial code
 * changes this, no per-line flag -- one language for the whole phone. */
static esp_err_t language_set_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char lang[8] = {0};
    form_field(body, "lang", lang, sizeof(lang));
    if (!lang[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "lang required");
        return ESP_OK;
    }
    board_language_set(lang);

    /* The page asked whether to fetch the voice pack in this language too, and the answer was yes:
     * start it and show its progress. */
    char voice[4] = "";
    if (form_field(body, "voice", voice, sizeof(voice)) && voice[0] == '1' && !weather_pack_blocker()) {
        weather_install(NULL);
        /* The board's pages pause for the download a moment from now, so a normal page would arrive without
         * its style sheet or not at all (seen on a payphone: a bare page). This one needs nothing more from
         * the board: it waits, asks now and then whether the download is over, and goes back when it is. */
        char back[128] = "", safe[128] = "/settings?tab=general";
        if (httpd_req_get_hdr_value_str(req, "Referer", back, sizeof(back)) == ESP_OK) {
            const char *path = strstr(back, "://");
            path = path ? strchr(path + 3, '/') : NULL;
            size_t k = 0;
            for (; path && path[k] && k < sizeof(safe) - 1; k++) {
                char c = path[k];
                if (!(isalnum((unsigned char)c) || strchr("/?=&_.-#", c))) { k = 0; break; }
            }
            if (path && k) { memcpy(safe, path, k); safe[k] = '\0'; }
        }
        char html[1300];
        int n = snprintf(html, sizeof(html),
            "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>Voice pack</title>"
            "<style>body{font:16px system-ui,sans-serif;max-width:34em;margin:3em auto;padding:0 1em}</style>"
            "<h1>Downloading the voice pack</h1>"
            "<p>The language is changed. The board is now downloading the voice pack for it, so the spoken "
            "messages match. This takes 2 to 3 minutes, and the board's pages pause meanwhile.</p>"
            "<p>Leave this page open: it goes back by itself when the download is done. Lifting a phone pauses "
            "the download until you hang up.</p><p id=\"vw\">Waiting...</p>"
            "<script>(function(){var n=0,t0=Date.now(),w=document.getElementById('vw');"
            "setInterval(function(){n++;w.textContent='Waiting... '+Math.round((Date.now()-t0)/1000)+' s';"
            "fetch('/api/weather',{cache:'no-store'}).then(function(r){return r.json();})"
            ".then(function(j){if(j.pack!=2&&n>2)location.replace('%s');}).catch(function(){});},5000);})();</script>",
            safe);
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, html, n);
    }

    /* Reachable from the header picker on every page, not just Settings ->
     * General, so bounce back to wherever it was actually used. */
    redirect_to_referer_or(req, "/settings?tab=general");
    return ESP_OK;
}

/* POST /offhook_alert -- form body [enabled=1&]seconds=N. An unchecked
 * checkbox submits nothing at all, so a missing `enabled` field means "off"
 * -- it can't be treated as "leave unchanged" the way blank password fields
 * elsewhere in this file are. */
static bool read_form_body(httpd_req_t *req, char *buf, size_t cap);

/* POST /ring_pattern -- use=alarm|timer&on=S&off=S&count=N[&test=1], times in
 * seconds (one decimal). test=1 also rings it once on line 1. */
static esp_err_t ring_pattern_handler(httpd_req_t *req)
{
    char body[128], use[8] = "", on[12] = "", offs[12] = "", count[6] = "", test[4] = "";
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "use", use, sizeof(use));
    form_field(body, "on", on, sizeof(on));
    form_field(body, "off", offs, sizeof(offs));
    form_field(body, "count", count, sizeof(count));
    form_field(body, "test", test, sizeof(test));
    board_ring_use_t u;
    if (!strcmp(use, "alarm")) u = BOARD_RING_ALARM;
    else if (!strcmp(use, "timer")) u = BOARD_RING_TIMER;
    else { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "use must be alarm or timer"); return ESP_OK; }
    double on_s = strtod(on, NULL), off_s = strtod(offs, NULL);
    int n = atoi(count);
    if (!(on_s > 0 && on_s <= 60) || !(off_s >= 0 && off_s <= 60) || n < 1 || n > 255) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad ring pattern"); return ESP_OK;
    }
    board_ring_pattern_t p = { .on_ms = (uint16_t)(on_s * 1000 + 0.5), .off_ms = (uint16_t)(off_s * 1000 + 0.5),
                               .count = (uint8_t)n };
    if (board_ring_pattern_set(u, p) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "couldn't save"); return ESP_OK;
    }
    p = board_ring_pattern_get(u);   /* as clamped */
    activity_log("%s ring: %u.%u s on, %u.%u s off, %u time%s", u == BOARD_RING_ALARM ? "Alarm" : "Timer",
                 p.on_ms / 1000, p.on_ms % 1000 / 100, p.off_ms / 1000, p.off_ms % 1000 / 100,
                 p.count, p.count == 1 ? "" : "s");
    if (test[0] == '1') {
        esp_err_t err = telephony_bell_pattern(0, p, false);
        if (err != ESP_OK) ESP_LOGI(TAG, "ring pattern test refused: %s", esp_err_to_name(err));
    }
    return redirect_to(req, u == BOARD_RING_ALARM ? "/settings?tab=clock#alarm" : "/settings?tab=clock#timer");
}

/* POST /icon_set -- form body icon=0|1|2 (browser tab icon, see board_icon_get()). */
static esp_err_t icon_set_handler(httpd_req_t *req)
{
    char body[32] = "", v[4] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    form_field(body, "icon", v, sizeof(v));
    if (v[0] >= '0' && v[0] <= '2') board_icon_set((uint8_t)(v[0] - '0'));
    return redirect_to(req, "/settings?tab=general");
}

/* POST /alarm_quiet -- form body [on=1]: alarms ring during quiet hours. */
static esp_err_t alarm_quiet_handler(httpd_req_t *req)
{
    char body[64] = "", on[4] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    form_field(body, "on", on, sizeof(on));
    board_alarm_quiet_override_set(on[0] == '1');
    return redirect_to(req, "/settings?tab=clock#alarm");
}

/* POST /jitter_buffer -- form body form=1[&enabled=1], or action=dismiss (the
 * banner's "Don't suggest again"). */
static esp_err_t jitter_buffer_handler(httpd_req_t *req)
{
    char body[64] = "", enabled[4] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    char action[12] = "";
    form_field(body, "action", action, sizeof(action));
    if (!strcmp(action, "dismiss")) {
        rtp_jitter_buffer_hint_dismiss();
        return redirect_to(req, "/");
    }
    form_field(body, "enabled", enabled, sizeof(enabled));
    rtp_jitter_buffer_set(enabled[0] == '1');
    return redirect_to(req, "/settings?tab=diag#jitbuf");
}

/* POST /voice_fx_enabled -- form body form=1[&enabled=1]. */
static esp_err_t voice_fx_enabled_handler(httpd_req_t *req)
{
    char body[64] = "", enabled[4] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    form_field(body, "enabled", enabled, sizeof(enabled));
    board_voice_fx_enabled_set(enabled[0] == '1');
    return redirect_to(req, "/settings?tab=phone");
}

/* POST /voice_fx_tune -- p<N>=value for any of VOICE_FX_PARAMS, plus live=1
 * (a slider while dragging: apply, don't save, plain-text reply) or
 * defaults=1 (save the defaults). */
static esp_err_t voice_fx_tune_handler(httpd_req_t *req)
{
    char body[256] = "", v[12], k[8];
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    bool defaults = form_field(body, "defaults", v, sizeof(v)) && v[0] == '1';
    for (int i = 0; i < VFX_NPARAMS; i++) {
        snprintf(k, sizeof(k), "p%d", i);
        if (defaults) voice_fx_set_param((voice_fx_param_t)i, VOICE_FX_PARAMS[i].def);
        else if (form_field(body, k, v, sizeof(v)) && v[0]) voice_fx_set_param((voice_fx_param_t)i, atoi(v));
    }
    if (form_field(body, "live", v, sizeof(v)) && v[0] == '1') {
        httpd_resp_sendstr(req, "ok\n");
        return ESP_OK;
    }
    int16_t all[VFX_NPARAMS];
    for (int i = 0; i < VFX_NPARAMS; i++) all[i] = (int16_t)voice_fx_param((voice_fx_param_t)i);
    board_voice_fx_tuning_set(all, VFX_NPARAMS);
    return redirect_to(req, "/settings?tab=phone");
}

/* POST /fx_key_set -- fx=N&key=K: the key that picks voice effect N during a
 * call (empty: its original key). Plain-text reply; 400 says why. */
static esp_err_t fx_key_set_handler(httpd_req_t *req)
{
    char body[64] = "", fx_s[8] = "", key[8] = "";
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "fx", fx_s, sizeof(fx_s));
    form_field(body, "key", key, sizeof(key));
    int fx = atoi(fx_s);
    if (key[0] && key[1]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "One key only: 0-9, * or #"); return ESP_OK;
    }
    esp_err_t err = telephony_fx_key_set(fx, key[0]);
    if (err == ESP_ERR_INVALID_STATE) {
        telephony_fx_key_t keys[TEL_FX_KEYED];
        telephony_fx_keys(keys);
        char msg[96] = "That key is already used by another voice effect";
        for (int i = 0; i < TEL_FX_KEYED; i++)
            if (keys[i].key == key[0])
                snprintf(msg, sizeof(msg), "Key %c already switches to the %s voice: change that one first",
                         key[0], voice_fx_name(keys[i].fx));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg); return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "The key must be 0-9, * or #"); return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save"); return ESP_OK;
    }
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

static esp_err_t intercom_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char enabled[8] = {0}, seconds[12] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    form_field(body, "seconds", seconds, sizeof(seconds));
    unsigned long secs = seconds[0] ? strtoul(seconds, NULL, 10) : 0;
    board_intercom_t cfg = { .enabled = (enabled[0] == '1'), .seconds = secs > 255 ? 255 : (uint8_t)secs };
    if (board_intercom_set(cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "seconds out of range");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=phone");
}

static esp_err_t offhook_alert_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char enabled[8] = {0}, seconds[12] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    form_field(body, "seconds", seconds, sizeof(seconds));

    board_offhook_alert_t cfg = {
        .enabled = (enabled[0] == '1'),
        .seconds = seconds[0] ? (uint32_t)strtoul(seconds, NULL, 10) : 0,
    };
    if (board_offhook_alert_set(cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "seconds out of range");
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=general");
}

/* POST /tone_lang_set -- form body [enabled=1]. Unchecked checkbox submits
 * nothing, same convention as offhook_alert_handler above. */
static esp_err_t tone_lang_set_handler(httpd_req_t *req)
{
    char body[64] = {0};
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }
    char enabled[8] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    board_tone_follow_language_set(enabled[0] == '1');
    {
        char region[8] = {0};
        form_field(body, "region", region, sizeof(region));
        if (region[0]) board_tone_region_set(region);
    }

    return redirect_to(req, "/settings?tab=phone");
}

/* POST /timezone_set -- form body tz=... (a POSIX TZ string; blank = UTC). */
/* POST /timezone_auto -- iana=<IANA zone name from the browser>. Applies the
 * matching zone from UI_TIMEZONES, but only while none has ever been chosen:
 * a saved choice is never overridden by whoever opens a page. Answers "set",
 * "chosen" (already decided) or "unknown" (no rule for that zone here). */
static esp_err_t timezone_auto_handler(httpd_req_t *req)
{
    static char body[160];
    READ_FORM_OR_RETURN(req, body);
    char iana[64] = "";
    form_field(body, "iana", iana, sizeof(iana));
    httpd_resp_set_type(req, "text/plain");
    if (board_timezone_is_chosen()) return httpd_resp_sendstr(req, "chosen");
    for (size_t i = 0; iana[0] && i < UI_TIMEZONES_N; i++) {
        /* exact match inside the comma-separated list */
        const char *p = UI_TIMEZONES[i].iana;
        size_t n = strlen(iana);
        while (p && *p) {
            const char *e = strchr(p, ',');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            if (len == n && strncmp(p, iana, n) == 0) {
                board_timezone_set(UI_TIMEZONES[i].tz);
                activity_log("Time zone set to %s from the browser (%s)",
                             UI_TIMEZONES[i].label, iana);
                return httpd_resp_sendstr(req, "set");
            }
            p = e ? e + 1 : NULL;
        }
    }
    return httpd_resp_sendstr(req, "unknown");
}

static esp_err_t timezone_set_handler(httpd_req_t *req)
{
    if (req->content_len >= WIFI_FORM_MAX_BODY) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_OK;
    }
    char body[WIFI_FORM_MAX_BODY] = {0};
    if (req->content_len > 0) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }

    char tz[BOARD_TZ_MAX] = {0};
    form_field(body, "tz", tz, sizeof(tz));
    board_timezone_set(tz); /* only fails on an NVS write error, nothing form-validatable */

    return redirect_to(req, "/settings?tab=general");
}

/* POST /mqtt -- [enabled=1&]host=..&user=..&pass=.. . A blank password keeps
 * the saved one unless the user is blank too. */
static esp_err_t mqtt_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    mqtt_ha_cfg_t c = mqtt_ha_get(), n = {0};
    char en[4] = {0}, rq[4] = {0};
    form_field(body, "enabled", en, sizeof(en));
    form_field(body, "rq", rq, sizeof(rq));
    form_field(body, "host", n.host, sizeof(n.host));
    form_field(body, "user", n.user, sizeof(n.user));
    form_field(body, "pass", n.pass, sizeof(n.pass));
    n.enabled = en[0] == '1';
    n.ring_quiet = rq[0] == '1';
    /* A blank password keeps the saved one, but only for the same broker and
     * user: never hand one broker's password to another. */
    if (!n.pass[0] && n.user[0] && !strcmp(n.host, c.host) && !strcmp(n.user, c.user))
        strlcpy(n.pass, c.pass, sizeof(n.pass));
    esp_err_t err = mqtt_ha_set(&n);
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Enter a broker: letters, digits, . - _ and :port only.");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Saved, but MQTT couldn't start (%s). Try again, or restart the board.",
                 esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, msg);
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=general");
}

/* POST /webhook -- url=<http://...|empty>[&test=1]. Saves the URL, then
 * with test=1 queues a "test" event to it. */
static esp_err_t webhook_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char url[WEBHOOK_URL_MAX] = {0}, test[4] = {0};
    form_field(body, "url", url, sizeof(url));
    form_field(body, "test", test, sizeof(test));
    if (webhook_url_set(url) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "URL must start with http:// (no https)");
        return ESP_OK;
    }
    if (test[0] == '1') webhook_event("test", 0, "test from the web UI");
    return redirect_to(req, "/settings?tab=general");
}

/* POST /quiet_hours -- form body [enabled=1&]start=HH:MM&end=HH:MM (the
 * values an <input type="time"> submits). An unchecked checkbox submits
 * nothing at all, same as offhook_alert_handler above -- missing `enabled`
 * means "off". */
static bool parse_hhmm(const char *s, uint8_t *h, uint8_t *m)
{
    unsigned hh, mm;
    if (sscanf(s, "%u:%u", &hh, &mm) != 2 || hh > 23 || mm > 59) return false;
    *h = (uint8_t)hh;
    *m = (uint8_t)mm;
    return true;
}

static esp_err_t quiet_hours_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char enabled[8] = {0}, start[8] = {0}, end[8] = {0}, tz[BOARD_TZ_MAX] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    form_field(body, "start", start, sizeof(start));
    form_field(body, "end", end, sizeof(end));
    /* Timezone now lives in this same form (see append_general_tab's Quiet
     * Hours card) -- applied here too rather than needing its own submit.
     * Only fails on an NVS write error, nothing form-validatable, same as
     * timezone_set_handler(). */
    if (form_field(body, "tz", tz, sizeof(tz))) board_timezone_set(tz);

    board_quiet_hours_t cfg = { .enabled = (enabled[0] == '1') };
    if (!parse_hhmm(start, &cfg.start_hour, &cfg.start_min) ||
        !parse_hhmm(end, &cfg.end_hour, &cfg.end_min) ||
        board_quiet_hours_set(cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad start/end time");
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=general");
}

/* POST /ha_enable -- form body [enabled=1]. Off stops webhook events and
 * turns MQTT off; the settings themselves are kept. */
static esp_err_t ha_enable_handler(httpd_req_t *req)
{
    char body[64] = {0};
    if (req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_OK;
    }
    if (req->content_len > 0) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }
    char en[4] = {0};
    form_field(body, "enabled", en, sizeof(en));
    bool on = en[0] == '1';
    board_feature_set("feat_ha", on);
    if (!on) {
        mqtt_ha_cfg_t c = mqtt_ha_get();
        if (c.enabled) { c.enabled = false; mqtt_ha_set(&c); }
    }
    return redirect_to(req, "/settings?tab=home");
}

/* POST /osc -- the feature bar ([enabled=1], no action), action=save
 * (host, port, lport, [accept=1]) or action=test. */
static esp_err_t osc_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char action[8] = {0}, v[OSC_HOST_MAX] = {0};
    form_field(body, "action", action, sizeof(action));
    osc_cfg_t c = osc_get();
    if (!strcmp(action, "test")) {
        osc_send_test();
        return redirect_to(req, "/settings?tab=osc");
    }
    if (!strcmp(action, "save")) {
        if (form_field(body, "host", v, sizeof(v))) strlcpy(c.host, v, sizeof(c.host));
        if (form_field(body, "port", v, sizeof(v))) c.port = (uint16_t)atoi(v);
        if (form_field(body, "lport", v, sizeof(v))) c.listen_port = (uint16_t)atoi(v);
        c.accept = form_field(body, "accept", v, sizeof(v)) && v[0] == '1';
    } else {
        c.enabled = form_field(body, "enabled", v, sizeof(v)) && v[0] == '1';
    }
    if (osc_set(&c) == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Set the computer's address and both ports before turning OSC on");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=osc");
}

/* POST /power_warning -- action=dismiss (acknowledge the brownout warning:
 * banner and amber LED off, counts kept) or action=clear (zero the restart
 * counts on Settings -> Hardware too). */
static esp_err_t power_warning_handler(httpd_req_t *req)
{
    char body[64] = {0};
    if (req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_OK;
    }
    if (req->content_len > 0) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }
    char action[12] = {0};
    form_field(body, "action", action, sizeof(action));
    if (!strcmp(action, "clear")) {
        board_restart_stats_clear();
        return redirect_to(req, "/settings?tab=hardware");
    }
    board_power_warning_clear();
    return redirect_to(req, "/");
}

/* POST /voip_enable -- form body enabled=1 (checkbox present) or nothing at
 * all (unchecked, with no other field on this form -- unlike idle_power/
 * quiet_hours/offhook_alert below, an all-off submit here is a genuinely
 * empty body, not something to reject as malformed). */
static esp_err_t voip_enable_handler(httpd_req_t *req)
{
    char body[64] = {0};
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }
    char enabled[8] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    voip_set_enabled(enabled[0] == '1');

    return redirect_to(req, "/settings?tab=voip");
}

/* POST /idle_power -- form body enabled=1 (checkbox present) + minutes=N. */
static esp_err_t idle_power_settings_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char enabled[8] = {0}, minutes[12] = {0}, max_savings[8] = {0},
         pause_audio[8] = {0}, cpu_scale[8] = {0};
    form_field(body, "cpu_scale", cpu_scale, sizeof(cpu_scale));
    form_field(body, "pause_audio", pause_audio, sizeof(pause_audio));
    form_field(body, "enabled", enabled, sizeof(enabled));
    form_field(body, "minutes", minutes, sizeof(minutes));
    form_field(body, "max_savings", max_savings, sizeof(max_savings));

    idle_power_cfg_t cfg = {
        .enabled = (enabled[0] == '1'),
        .minutes = minutes[0] ? (uint16_t)strtoul(minutes, NULL, 10) : 0,
        .max_savings = (max_savings[0] == '1'),
        .pause_audio = (pause_audio[0] == '1'),
        .cpu_scale = (cpu_scale[0] == '1'),
    };
    char bt_sleep[8] = {0};
    form_field(body, "bt_sleep_h", bt_sleep, sizeof(bt_sleep));
    if (bt_sleep[0]) bt_companion_sleep_hours_set((uint8_t)strtoul(bt_sleep, NULL, 10));

    esp_err_t err = idle_power_set(cfg);
    if (err != ESP_OK) {
        /* idle_power_set() only ever returns ESP_ERR_INVALID_ARG for a
         * genuinely out-of-range value -- anything else (an NVS write
         * failure, say) got mislabeled "minutes out of range" here before,
         * which sent someone chasing an off-by-one in a form field that was
         * never the actual problem. Log what really happened; only claim
         * it's the range specifically when it is. */
        ESP_LOGW(TAG, "idle_power_set failed: %s (minutes='%s' -> %u)",
                 esp_err_to_name(err), minutes, (unsigned)cfg.minutes);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            err == ESP_ERR_INVALID_ARG ? "minutes out of range" : "failed to save (see device log)");
        return ESP_OK;
    }

    httpd_resp_set_status(req, "303 See Other");
    /* This card actually lives on the Hardware tab (see
     * append_hardware_tab()) -- fixing a stale redirect left over from
     * before it moved there from General. */
    httpd_resp_set_hdr(req, "Location", "/settings?tab=hardware");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* POST /answering_machine -- form body line=N, enabled=1 (checkbox),
 * rings=N, max_secs=N, no_other=1 (checkbox, 2-line boards only). */
static esp_err_t answering_machine_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char lstr[4] = {0}, enabled[8] = {0}, rings[8] = {0}, max_secs[12] = {0}, other[8] = {0};
    form_field(body, "line", lstr, sizeof(lstr));
    form_field(body, "enabled", enabled, sizeof(enabled));
    form_field(body, "rings", rings, sizeof(rings));
    form_field(body, "max_secs", max_secs, sizeof(max_secs));
    form_field(body, "no_other", other, sizeof(other));

    int line = lstr[0] ? atoi(lstr) : -1;
    board_am_cfg_t cfg = {
        .enabled = (enabled[0] == '1'),
        .rings = rings[0] ? (uint8_t)strtoul(rings, NULL, 10) : 0,
        .max_ms = max_secs[0] ? (uint32_t)strtoul(max_secs, NULL, 10) * 1000 : 0,
        .other_line = (other[0] != '1'),
    };
    if (line < 0 || line >= 2 || board_am_set(line, cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad line or values out of range");
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=phone");
}

/* POST /record_max_ms -- form body seconds=N (whole seconds; board.h stores
 * ms). Mirrors offhook_alert_handler's shape. */
static esp_err_t record_max_ms_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char seconds[12] = {0};
    form_field(body, "seconds", seconds, sizeof(seconds));
    uint32_t ms = seconds[0] ? (uint32_t)strtoul(seconds, NULL, 10) * 1000 : 0;
    if (board_record_max_ms_set(ms) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "seconds out of range");
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /board_hw_set -- form body variant=2line|1line_sd|1line_nosd. The
 * human's explicit confirmation of which GPIO18-21 peripheral is actually
 * populated on this board (board.h's board_hw_config_set()) -- see that
 * file's doc comment for why this can't be guessed automatically. Takes
 * effect on reboot, same as every other hardware config in this project. */
static esp_err_t board_hw_set_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    /* "lines" is the GPIO18-21 either/or; "bt" is independent of it. Accepts
     * the field under its old name "variant" too, so the first-boot banner's
     * form (and any bookmarked POST) keeps working. */
    char variant[16] = {0}, bt[12] = {0}, reboot[4] = {0};
    form_field(body, "lines", variant, sizeof(variant));
    form_field(body, "reboot", reboot, sizeof(reboot));
    if (!variant[0]) form_field(body, "variant", variant, sizeof(variant));
    form_field(body, "bt", bt, sizeof(bt));

    board_hw_config_t cfg;
    if (strcmp(variant, "2line") == 0) {
        /* SMD6: the microSD card is on its own pins, so two lines can have it too. */
        cfg = (board_hw_config_t){ .num_lines = 2, .has_microsd = BOARD_LINE1_ON_EXPANDER };
    } else if (strcmp(variant, "1line_sd") == 0) {
        cfg = (board_hw_config_t){ .num_lines = 1, .has_microsd = true };
    } else if (strcmp(variant, "1line_nosd") == 0) {
        cfg = (board_hw_config_t){ .num_lines = 1, .has_microsd = false };
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown variant");
        return ESP_OK;
    }
    /* A form that doesn't carry the field at all (the first-boot banner)
     * mustn't silently clear a module someone already declared fitted. */
    /* "bt" is none/bm64/bt401; older forms sent 0/1 (1 meant BM64). */
    if (!bt[0]) {
        board_hw_config_t was = board_hw_config_get();
        cfg.bt_module = was.bt_module;
        cfg.bt_autodetect = was.bt_autodetect;
    } else if (strcmp(bt, "auto") == 0) {
        cfg.bt_module = BOARD_BT_NONE;
        cfg.bt_autodetect = true;
    } else if (strcmp(bt, "bt401") == 0) cfg.bt_module = BOARD_BT_BT401;
    else if (strcmp(bt, "bm64") == 0 || strcmp(bt, "1") == 0) cfg.bt_module = BOARD_BT_BM64;
    else cfg.bt_module = BOARD_BT_NONE;
    if (cfg.bt_module == BOARD_BT_NONE && bt_companion_enabled()) bt_companion_set_enabled(false);
    cfg.has_bt_module = cfg.bt_module != BOARD_BT_NONE;
    board_hw_config_set(cfg);

    /* "Save and reboot": the new settings only take effect at boot. Never
     * cut off a call for it -- the settings stay saved either way. */
    if (reboot[0] == '1') {
        int n = board_hw_config_get().num_lines;
        bool idle = true;
        for (int l = 0; l < n; l++) if (telephony_state(l) != TEL_IDLE) idle = false;
        if (!idle) {
            return send_reboot_page(req, "Saved, not rebooted",
                "<p>A phone line is in use, so the board didn't reboot. The settings are saved and "
                "take effect at the next reboot: hang up, then press <b>Save and reboot</b> again.</p>"
                "<p><a href=\"/settings?tab=hardware#hwconfig\">Back to Board hardware</a></p>", false);
        }
        activity_log("Rebooting to apply the board hardware settings");
        return send_restart_page(req, "Saved \xe2\x80\x94 restarting",
            "<p>The board is restarting with the new hardware settings. This page goes back to "
            "Board hardware when it's up again.</p>", "/settings?tab=hardware#hwconfig", 25, true);
    }

    /* Also appears on the Status page's first-boot banner -- see
     * board_name_handler's matching comment just above. */
    redirect_to_referer_or(req, "/settings?tab=general");
    return ESP_OK;
}

/* POST /board_type_confirm -- records the currently-running binary's
 * compile-time board type (board_pcb_variant_name()) as correct for this
 * physical board, clearing board_type_mismatch(). Only reachable when a
 * mismatch is already showing (the Hardware tab only renders this card
 * then) -- the confirm() dialog on the form itself is the only real guard,
 * same pattern as /sd_format. */
static esp_err_t board_type_confirm_handler(httpd_req_t *req)
{
    esp_err_t err = board_type_confirm();
    if (err == ESP_OK) {
        activity_log("Board type confirmed after a mismatch");
    } else {
        ESP_LOGW(TAG, "board_type_confirm failed: %s", esp_err_to_name(err));
    }
    return redirect_to(req, "/settings?tab=hardware");
}

/* POST /bt_enable_set -- form body [enabled=1]. Master switch for the
 * Bluetooth companion link (bt_companion_set_enabled()) -- unlike VOIP's
 * equivalent, this takes effect immediately (starts/stops the UART task
 * right away), so no "reboot to apply" wording here. */
static esp_err_t bt_enable_set_handler(httpd_req_t *req)
{
    if (req->content_len >= WIFI_FORM_MAX_BODY) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_OK;
    }
    char body[WIFI_FORM_MAX_BODY] = {0};
    if (req->content_len > 0) {
        int r = recv_all(req, body, req->content_len);
        if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
        body[r] = '\0';
    }
    char enabled[8] = {0};
    form_field(body, "enabled", enabled, sizeof(enabled));
    bt_companion_set_enabled(enabled[0] == '1');

    return redirect_to(req, "/settings?tab=bluetooth");
}

/* POST /bt_pair -- no form body. Tells the companion board to enter
 * pairing mode; a no-op 400 if it's not enabled/linked (button is
 * server-rendered disabled in that case too, see append_bluetooth_tab(),
 * but a direct POST could still reach here). */
static esp_err_t bt_pair_handler(httpd_req_t *req)
{
    esp_err_t err = bt_companion_start_pairing();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "companion board not connected");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=bluetooth");
}

/* POST /bt_config_check -- no form body. Checks (and repairs) the BM64's
 * EEPROM bytes needed for analog audio out. Deliberately synchronous even
 * though it takes ~15 seconds: it's a rare maintenance action, and the
 * report it leaves behind is what the page renders after the redirect
 * (bt_companion_config_last_report()). Bluetooth drops for the duration --
 * IBDK mode involves two module resets -- so any paired phone disconnects
 * and has to reconnect afterward. */
static esp_err_t bt_config_check_handler(httpd_req_t *req)
{
    esp_err_t err = bt_companion_config_check(true, NULL);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "this board has no GPIO control of the BM64 mode pins");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=bluetooth");
}

/* ---- hardware bring-up check (selftest.h) ----
 * All five are plain form POSTs that redirect back to the Diagnostics tab, so
 * the walkthrough works without JavaScript and each step's result is visible
 * in the re-rendered table. */

static esp_err_t selftest_begin_handler(httpd_req_t *req)
{
    selftest_begin();
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

/* Reads the "id" form field into out. Returns false if absent/too long. */
static bool selftest_form_id(httpd_req_t *req, char *out, size_t out_len, char *body, size_t body_cap)
{
    if (req->content_len == 0 || req->content_len >= body_cap) return false;
    int r = recv_all(req, body, req->content_len);
    if (r <= 0) return false;
    body[r] = '\0';
    form_field(body, "id", out, out_len);
    return out[0] != '\0';
}

static esp_err_t selftest_action_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY], id[SELFTEST_ID_MAX] = {0};
    if (!selftest_form_id(req, id, sizeof(id), body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing id");
        return ESP_OK;
    }
    selftest_run_action_async(id, 15000);
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

static esp_err_t selftest_stimulus_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY], id[SELFTEST_ID_MAX] = {0};
    if (!selftest_form_id(req, id, sizeof(id), body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing id");
        return ESP_OK;
    }
    selftest_stimulus_async(id);
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

static esp_err_t selftest_answer_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY], id[SELFTEST_ID_MAX] = {0}, ok[4] = {0};
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form body");
        return ESP_OK;
    }
    int r = recv_all(req, body, req->content_len);
    if (r <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[r] = '\0';
    form_field(body, "id", id, sizeof(id));
    form_field(body, "ok", ok, sizeof(ok));
    if (id[0]) selftest_answer(id, ok[0] == '1');
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

static esp_err_t selftest_save_handler(httpd_req_t *req)
{
    selftest_history_append();
    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

/* POST /voip_set -- form body server=..&user0=..&pass0=..[&user1=..&pass1=..].
 * Blank password fields mean "leave unchanged" (voip_set_config() already
 * treats a NULL field that way; empty-string form fields are passed as
 * NULL here for the same reason the WiFi form does). user1 is the one
 * exception: unlike a password, there's no need to hide it, so a blank
 * user1 field is passed through as "" (not collapsed to NULL) -- this is
 * how you actually clear a stale/unused line 2, e.g. a 1-line board that
 * still has a leftover line-2 account from before it was reconfigured, and
 * otherwise retries registering it forever. Clearing user1 also clears
 * pass1 (an orphaned password serves no purpose once its extension is
 * gone). Applies at once (see voip_set_config()), same as the console's sip_set
 * command: a changed account unregisters the old one first. */
/* Server + two users + two passwords at full length, fully %XX-encoded. */
#define VOIP_FORM_MAX_BODY 1024

static esp_err_t voip_set_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char server[64] = {0}, user0[32] = {0}, pass0[48] = {0}, user1[32] = {0}, pass1[48] = {0};
    form_field(body, "server", server, sizeof(server));
    form_field(body, "user0", user0, sizeof(user0));
    form_field(body, "pass0", pass0, sizeof(pass0));
    form_field(body, "user1", user1, sizeof(user1));
    form_field(body, "pass1", pass1, sizeof(pass1));

    /* A blank extension defaults to the line's board-to-board number (4 digits),
     * so one number works at home and on a server (555 + it, from the server). */
    if (server[0] && !user0[0] && !voip_user(0)[0] && strlen(homecall_number(0)) == 4)
        strlcpy(user0, homecall_number(0), sizeof(user0));
    if (server[0] && !user1[0] && !voip_user(1)[0] && board_hw_config_get().num_lines > 1 &&
        strlen(homecall_number(1)) == 4)
        strlcpy(user1, homecall_number(1), sizeof(user1));

    voip_set_config(server[0] ? server : NULL, user0[0] ? user0 : NULL, pass0[0] ? pass0 : NULL,
                     user1, user1[0] ? (pass1[0] ? pass1 : NULL) : "");

    return redirect_to(req, "/settings?tab=voip");
}

/* POST /voip_pt -- the Dialing mode card: mode0/esc0/hot0[/mode1/esc1/hot1],
 * sippfx, sipdig, pause and fallback=1 (checkbox). Nothing is saved unless
 * every value is good. Applies from the next off-hook. */
static const char *dial_mode_name(uint8_t m)
{
    return m == VOIP_DIAL_SERVER ? "server numbers first" :
           m == VOIP_DIAL_DISA   ? "server dial tone" : "phone codes first";
}

static esp_err_t voip_pt_handler(httpd_req_t *req)
{
    char body[640];
    READ_FORM_OR_RETURN(req, body);
    int nl = (board_hw_config_get().num_lines > 1 || voip_user(1)[0]) ? 2 : 1;
    voip_pt_cfg_t cfg[2];
    const char *err = NULL;
    static char errbuf[240];
    for (int l = 0; l < nl && !err; l++) {
        char key[8], mode[12] = "", hot[48] = "", esc[16] = "";
        snprintf(key, sizeof(key), "mode%d", l); form_field(body, key, mode, sizeof(mode));
        snprintf(key, sizeof(key), "hot%d", l);  form_field(body, key, hot, sizeof(hot));
        snprintf(key, sizeof(key), "esc%d", l);  form_field(body, key, esc, sizeof(esc));
        cfg[l] = voip_pt_get(l);
        cfg[l].mode = !strcmp(mode, "server") ? VOIP_DIAL_SERVER :
                      !strcmp(mode, "disa")   ? VOIP_DIAL_DISA : VOIP_DIAL_LOCAL;
        if (!hot[0]) strlcpy(hot, "dialtone", sizeof(hot));
        if (!voip_pt_hotline_valid(hot)) {
            err = "The dial tone extension takes 1 to 31 letters, digits, - and _.";
        } else if (!voip_pt_escape_valid(esc)) {
            err = "The local codes prefix takes up to 7 of 0-9, * and #.";
        } else if (cfg[l].mode != VOIP_DIAL_LOCAL && payphone_on_line(l)) {
            err = "A payphone line has to use phone codes first.";
        } else if (cfg[l].mode != VOIP_DIAL_LOCAL && !voip_user(l)[0]) {
            err = l ? "Line 2 has no number on the SIP server yet: set one first."
                    : "Line 1 has no number on the SIP server yet: set one first.";
        } else {
            strlcpy(cfg[l].hotline, hot, sizeof(cfg[l].hotline));
            strlcpy(cfg[l].escape, esc, sizeof(cfg[l].escape));
        }
    }
    char pfx[16] = "", dig[8] = "", pause[8] = "";
    form_field(body, "sippfx", pfx, sizeof(pfx));
    form_field(body, "sipdig", dig, sizeof(dig));
    form_field(body, "pause", pause, sizeof(pause));
    dialplan_code_normalize(pfx);
    int digits = dig[0] ? atoi(dig) : dialplan_sip_digits();
    int pause_s = pause[0] ? atoi(pause) : dialplan_pause_s();
    if (!err && strcmp(pfx, dialplan_sip_prefix()) != 0) {
        const char *why = dialplan_sip_prefix_problem(pfx);
        if (why) { snprintf(errbuf, sizeof(errbuf), "SIP prefix: %s.", why); err = errbuf; }
    }
    if (!err && (digits < 0 || digits > DIALPLAN_SIP_DIGITS_MAX)) {
        snprintf(errbuf, sizeof(errbuf), "Digits after the SIP prefix: 0 to %d.", DIALPLAN_SIP_DIGITS_MAX);
        err = errbuf;
    }
    if (!err && (pause_s < DIALPLAN_PAUSE_MIN_S || pause_s > DIALPLAN_PAUSE_MAX_S)) {
        snprintf(errbuf, sizeof(errbuf), "The pause that ends a number: %d to %d seconds.",
                 DIALPLAN_PAUSE_MIN_S, DIALPLAN_PAUSE_MAX_S);
        err = errbuf;
    }
    if (err) {
        s_pt_ok = false;
        strlcpy(s_pt_msg, err, sizeof(s_pt_msg));
        return redirect_to(req, "/settings?tab=voip#dialmode");
    }
    esp_err_t e = ESP_OK;
    for (int l = 0; l < nl && e == ESP_OK; l++) e = voip_pt_set(l, &cfg[l]);
    if (e == ESP_OK && (strcmp(pfx, dialplan_sip_prefix()) || digits != dialplan_sip_digits()))
        e = dialplan_sip_set(pfx, digits);
    if (e == ESP_OK && pause_s != dialplan_pause_s()) e = dialplan_set_pause_s(pause_s);
    char fb[4] = "";
    form_field(body, "fallback", fb, sizeof(fb));
    if (e == ESP_OK) e = voip_pt_set_fallback(fb[0] == '1');
    s_pt_ok = e == ESP_OK;
    if (s_pt_ok) {
        strlcpy(s_pt_msg, "Saved. Lift the handset to use it.", sizeof(s_pt_msg));
        activity_log("Dialing: line 1 %s%s%s; SIP prefix %s, %d s pause", dial_mode_name(cfg[0].mode),
                     nl > 1 ? ", line 2 " : "", nl > 1 ? dial_mode_name(cfg[1].mode) : "",
                     dialplan_sip_prefix(), dialplan_pause_s());
    } else {
        snprintf(s_pt_msg, sizeof(s_pt_msg), "Couldn't save: %s", esp_err_to_name(e));
    }
    return redirect_to(req, "/settings?tab=voip#dialmode");
}

/* POST /voip_check -- form body number=..&server=.. . `server` comes from
 * the Check form's hidden field, kept in sync with whatever's currently
 * typed in the Save form's server field (voipSyncCheckServer() in
 * append_voip_tab()) -- so typing a new server and checking a number
 * against it doesn't require saving that server first. Falls back to the
 * currently-saved voip_server() if `server` arrives empty (no JS). Uses
 * voip_probe_number()'s best-effort SIP OPTIONS probe (blocks up to ~2s),
 * which can only ever confirm "free", never "taken" for sure -- see that
 * function's own doc comment. Redirects back to the VOIP tab with the
 * result in the query string, same request/redirect/re-render pattern as
 * every other form on this page -- no
 * separate JSON/AJAX endpoint needed. */
static esp_err_t voip_check_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char number[8] = {0}, server_buf[64] = {0};
    form_field(body, "number", number, sizeof(number));
    form_field(body, "server", server_buf, sizeof(server_buf));
    const char *server = server_buf[0] ? server_buf : voip_server();

    /* Digits only, 2-6 chars (matches the HTML pattern= and dialplan's own
     * valid_code() range) -- `number` lands straight in a redirect Location
     * header below, so this is a correctness AND a header-injection guard,
     * not just cosmetic. */
    size_t nlen = strlen(number);
    bool ok = nlen >= 2 && nlen <= 6;
    for (size_t i = 0; ok && i < nlen; i++) ok = number[i] >= '0' && number[i] <= '9';

    char loc[80];
    if (ok && server[0]) {
        voip_probe_result_t pr = VOIP_PROBE_UNKNOWN;
        voip_probe_number(server, number, &pr);
        const char *result = pr == VOIP_PROBE_FREE ? "free" : pr == VOIP_PROBE_TAKEN ? "taken" : "unknown";
        snprintf(loc, sizeof(loc), "/settings?tab=voip&checked=%s&result=%s", number, result);
    } else {
        snprintf(loc, sizeof(loc), "/settings?tab=voip");
    }
    return redirect_to(req, loc);
}

/* GET /join -- the page an invite QR code opens: http://<board>.local/join#s=<server>&k=<key>&c=<code>.
 * The values ride in the #fragment, which the phone's browser never sends anywhere; this page's script
 * copies them into a form, so nothing is saved until the person presses Connect. */
static esp_err_t join_page_handler(httpd_req_t *req)
{
    char *buf = malloc(PAGE_CHUNK);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    size_t cap = PAGE_VIRTUAL_CAP;
    page_stream_t ps;
    httpd_resp_set_type(req, "text/html");
    page_stream_begin(&ps, req, buf);
    int off = append_page_head(buf, cap, 0, "Join a VoIP server", "/settings", false);
    off = appendf(buf, cap, off,
        "</header><main><div class=\"card\"><h2>Connect to a phone server</h2>"
        "<p id=\"jintro\">Someone sent you an invite for this board.</p>"
        "<form method=\"POST\" action=\"/voip_join\" class=\"settings-form\">"
        "<label>Server <input name=\"url\" id=\"jurl\" readonly></label>"
        "<input type=\"hidden\" name=\"key\" id=\"jkey\">"
        "<label>Invite code <input name=\"code\" id=\"jcode\" readonly placeholder=\"none\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Connect</button>"
        "<a href=\"/settings?tab=voip\">Cancel</a></div></form>"
        "<p class=\"hint\">Connect saves the server and key on this board. Then pick a number and press "
        "Register; the board joins the invite's circle when it registers.</p></div>"
        "<script>(function(){var h=new URLSearchParams(location.hash.slice(1));"
        "var s=h.get('s')||'',k=h.get('k')||'',c=h.get('c')||'';"
        "if(!s||!k){document.getElementById('jintro').textContent='This link is missing its server or key: "
        "ask for a new one, or set it up under Settings, VOIP.';}"
        "document.getElementById('jurl').value=s;document.getElementById('jkey').value=k;"
        "document.getElementById('jcode').value=c;history.replaceState(null,'',location.pathname);})();</script>"
        "</main></body></html>");
    (void)off;
    page_stream_end(&ps);
    free(buf);
    return ESP_OK;
}

/* POST /voip_join -- url=, key=, code= from the /join page. */
static esp_err_t voip_join_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char url[200] = "", key[128] = "", code[24] = "";
    form_field(body, "url", url, sizeof(url));
    form_field(body, "key", key, sizeof(key));
    form_field(body, "code", code, sizeof(code));
    s_prov_cfg_ok = false;
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "The invite's server address isn't valid");
    } else if (voip_prov_set_url(url) != ESP_OK || voip_prov_set_key(key) != ESP_OK) {
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "The invite's key isn't valid: ask for a new invite");
    } else {
        voip_prov_set_pending_code(code);
        s_prov_cfg_ok = voip_prov_refresh(s_prov_cfg_msg, sizeof(s_prov_cfg_msg)) == ESP_OK;
        if (s_prov_cfg_ok && voip_prov_pending_code()[0]) {
            size_t n = strlen(s_prov_cfg_msg);
            snprintf(s_prov_cfg_msg + n, sizeof(s_prov_cfg_msg) - n,
                     ". Now pick a number and press Register: you'll join the circle too");
        }
    }
    activity_log("VoIP invite: %s", s_prov_cfg_msg);
    return redirect_to(req, "/settings?tab=voip#provcfg");
}

/* POST /voip_circle -- action=create|invite|join|leave|member|refresh, name=, circle=, code=,
 * listed= (member: whether the others in the circle see this board). */
static esp_err_t voip_circle_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char action[12] = "", name[64] = "", circle[16] = "", code[24] = "", listed[4] = "";
    form_field(body, "action", action, sizeof(action));
    form_field(body, "name", name, sizeof(name));
    form_field(body, "circle", circle, sizeof(circle));
    form_field(body, "code", code, sizeof(code));
    form_field(body, "listed", listed, sizeof(listed));
    s_circle_msg[0] = '\0';
    esp_err_t err;
    if (strcmp(action, "refresh") == 0) {
        err = voip_prov_circles_refresh(s_circle_msg, sizeof(s_circle_msg));
    } else if (strcmp(action, "member") == 0) {
        char arg[16 + 3];
        snprintf(arg, sizeof(arg), "%s|%c", circle, listed[0] ? '1' : '0');
        err = voip_prov_circle(action, arg, NULL, 0, s_circle_msg, sizeof(s_circle_msg));
    } else {
        const char *arg = strcmp(action, "create") == 0 ? name : strcmp(action, "join") == 0 ? code : circle;
        err = voip_prov_circle(action, arg, NULL, 0, s_circle_msg, sizeof(s_circle_msg));
        if (err == ESP_OK && strcmp(action, "invite") == 0) {
            size_t n = strlen(s_circle_msg);
            snprintf(s_circle_msg + n, sizeof(s_circle_msg) - n, ". It works once, for 7 days.");
        }
    }
    if (err == ESP_ERR_INVALID_ARG && !s_circle_msg[0]) snprintf(s_circle_msg, sizeof(s_circle_msg), "Unknown action");
    s_circle_ok = err == ESP_OK;
    activity_log("Circles: %s", s_circle_msg);
    return redirect_to(req, "/settings?tab=voip#circlemsg");
}

/* POST /voip_prov_config -- url=..&key=.. (blank key keeps the saved one). */
/* After Save: a line can already register with the SIP server (its account typed in by hand
 * or copied from another board) while this board has never registered it with the
 * provisioner, so it has no board token: no Circles, no Release. Ask the server about each
 * such number and say under the line what to do. One extra request per numbered line, only
 * while not signed up; the message reuses the line's existing result buffer (no new RAM). */
static void prov_check_unclaimed_lines(void)
{
    if (voip_prov_enrolled()) return;
    int lines = board_hw_config_get().num_lines > 1 ? 2 : 1;
    for (int line = 0; line < lines; line++) {
        const char *cur = voip_user(line);
        if (!all_digits(cur)) continue;
        bool avail = false;
        char msg[VOIP_PROV_MSG_LEN];
        s_prov_line_override[line] = false;
        if (voip_prov_check(cur, &avail, msg, sizeof(msg)) != ESP_OK) {
            continue;   /* the connection message above already says what went wrong */
        } else if (avail) {
            s_prov_line_ok[line] = false;
            snprintf(s_prov_line_msg[line], VOIP_PROV_MSG_LEN,
                     "%s isn't registered with the provisioner from this board yet: press Register "
                     "to keep it (needed for Circles)", cur);
        } else {
            s_prov_line_ok[line] = false;
            snprintf(s_prov_line_msg[line], VOIP_PROV_MSG_LEN,
                     "%s belongs to another board on the server (one this replaced?). Remove that "
                     "board on the admin page, then press Register", cur);
        }
    }
}

static esp_err_t voip_prov_config_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char url[100] = {0}, key[84] = {0};
    form_field(body, "url", url, sizeof(url));
    form_field(body, "key", key, sizeof(key));
    s_prov_cfg_ok = false;
    if (voip_prov_set_url(url) != ESP_OK) {
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "The address must start with http:// or https://");
    } else if (key[0] && voip_prov_set_key(key) != ESP_OK) {
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "That doesn't look like an enrollment key (name.secret)");
    } else if (voip_prov_url()[0] && (voip_prov_has_key() || voip_prov_enrolled())) {
        /* Confirms the address and key work, and fetches the number range. */
        s_prov_cfg_ok = voip_prov_refresh(s_prov_cfg_msg, sizeof(s_prov_cfg_msg)) == ESP_OK;
        if (s_prov_cfg_ok) prov_check_unclaimed_lines();
    } else {
        s_prov_cfg_ok = true;
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "Saved");
    }
    return redirect_to(req, "/settings?tab=voip#provcfg");
}

/* POST /voip_prov_find -- looks for a provisioner over mDNS and saves its
 * address (and a key, if one was typed in the same form). */
static esp_err_t voip_prov_find_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char key[84] = {0};
    form_field(body, "key", key, sizeof(key));
    if (key[0]) voip_prov_set_key(key);

    char url[100], name[64];
    s_prov_cfg_ok = voip_prov_discover(url, sizeof(url), name, sizeof(name)) == ESP_OK;
    if (s_prov_cfg_ok) {
        voip_prov_set_url(url);
        if (voip_prov_has_key() || voip_prov_enrolled()) {
            char more[VOIP_PROV_MSG_LEN];
            voip_prov_refresh(more, sizeof(more));
            snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "Found %.40s. %.100s", name, more);
        } else {
            snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg), "Found %.60s at %.80s", name, url);
        }
    } else {
        snprintf(s_prov_cfg_msg, sizeof(s_prov_cfg_msg),
                 "No provisioner found on this network -- type its address instead");
    }
    return redirect_to(req, "/settings?tab=voip#provcfg");
}

/* POST /voip_prov_line -- line=0|1&number=..&action=check|register|release. */
static esp_err_t voip_prov_line_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char line_s[4] = {0}, number[16] = {0}, action[12] = {0}, label[64] = {0};
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "number", number, sizeof(number));
    form_field(body, "action", action, sizeof(action));
    bool have_label = form_field(body, "label", label, sizeof(label));
    int line = atoi(line_s) ? 1 : 0;
    char *msg = s_prov_line_msg[line];
    bool *ok = &s_prov_line_ok[line];

    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (strcmp(action, "check") == 0) {
        bool available = false;
        err = voip_prov_check(number, &available, msg, VOIP_PROV_MSG_LEN);
        *ok = err == ESP_OK && available;
        /* Leave a free number in the box so Register is one click; empty a taken one. */
        s_prov_line_override[line] = true;
        snprintf(s_prov_line_num[line], sizeof(s_prov_line_num[line]), "%s", *ok ? number : "");
    } else if (strcmp(action, "label") == 0) {
        err = voip_prov_set_label(line, label, all_digits(voip_user(line)), msg, VOIP_PROV_MSG_LEN);
        *ok = err == ESP_OK;
        s_prov_line_override[line] = false;
    } else if (strcmp(action, "register") == 0) {
        /* The name goes with the registration: saved here, sent by register. */
        if (have_label) voip_prov_set_label(line, label, false, msg, VOIP_PROV_MSG_LEN);
        err = voip_prov_register(line, number, msg, VOIP_PROV_MSG_LEN);
        *ok = err == ESP_OK;
        s_prov_line_override[line] = false;
        if (*ok) {
            /* A page that waits for the restart, rather than a redirect to the
             * VoIP tab: that looked normal for the second before the board
             * went down, and a click on it (Save name, say) was lost. */
            char emsg[VOIP_PROV_MSG_LEN * 6], body_html[VOIP_PROV_MSG_LEN * 6 + 96], back[48];
            html_escape(msg, emsg, sizeof(emsg));
            snprintf(body_html, sizeof(body_html),
                     "<p>%s.</p><p class=\"hint\">The board restarts to connect with its number.</p>", emsg);
            snprintf(back, sizeof(back), "/settings?tab=voip#provline%d", line);
            strlcat(msg, ". Restarting to connect...", VOIP_PROV_MSG_LEN);
            activity_log("VoIP provisioner: %s", msg);
            return send_restart_page(req, "Restarting to connect", body_html, back, 25, true);
        }
    } else if (strcmp(action, "release") == 0) {
        err = voip_prov_release(line, msg, VOIP_PROV_MSG_LEN);
        *ok = err == ESP_OK;
        s_prov_line_override[line] = false;
    } else {
        *ok = false;
        snprintf(msg, VOIP_PROV_MSG_LEN, "Unknown action");
    }
    activity_log("VoIP provisioner: %s", msg);
    char loc[40];
    snprintf(loc, sizeof(loc), "/settings?tab=voip#provline%d", line);
    return redirect_to(req, loc);
}

/* POST /voip_setup_password -- form body password=.. . Sets the shared
 * "setup" secret (voip_set_setup_password()) used by gen_prompt.py --sync
 * and GET /api/prompt_requests -- see voip_setup_password()'s doc comment
 * in voip.h. Takes effect immediately, no reboot. Blank means "leave
 * unchanged", same convention as the main VOIP form. */
static esp_err_t voip_setup_password_handler(httpd_req_t *req)
{
    char body[VOIP_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char password[80] = {0};
    form_field(body, "password", password, sizeof(password));
    if (password[0]) voip_set_setup_password(password);

    return redirect_to(req, "/settings?tab=general");
}

/* POST /log_level -- form body level=<name>. Persists + applies (logctl). */
static esp_err_t log_level_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char level[16] = {0};
    form_field(body, "level", level, sizeof(level));
    esp_log_level_t lvl = logctl_level_from_name(level);
    if (lvl > ESP_LOG_VERBOSE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad level");
        return ESP_OK;
    }
    logctl_set_level(lvl);

    return redirect_to(req, "/settings?tab=diag");
}

/* ---- Test / DVT-harness endpoints ----
 * All plain-text responses ("ok\n" / an error string) so a host script can
 * parse them trivially; state is read back from /api/status. These are LAN
 * bring-up/test hooks with no auth, same posture as the rest of this UI. */

/* Reads a single urlencoded form field from the request body into `out`.
 * Returns false on a body that's missing/oversized/unreadable. */
static bool read_form_body(httpd_req_t *req, char *body, size_t cap)
{
    if (req->content_len == 0 || req->content_len >= cap) return false;
    int r = recv_all(req, body, req->content_len);
    if (r <= 0) return false;
    body[r] = '\0';
    return true;
}

/* POST /test/mode  body on=0|1 -- enable/disable telephony injection test mode. */
/* Ringing is the one bench test that can't just be left running: it puts
 * ~60 Vrms on the line. One-shot timer stops it rather than blocking the
 * single httpd worker for the duration. */

/* POST /wifi_forget -- drop one saved network. Deliberately does not touch
 * the live connection: forgetting the network you're currently on shouldn't
 * knock the board off the air mid-session, it just won't be chosen next
 * time. */
static esp_err_t wifi_forget_handler(httpd_req_t *req)
{
    char body[128], ssid[33] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "ssid", ssid, sizeof(ssid));
    if (ssid[0]) wifi_known_remove(ssid);
    return redirect_to(req, "/settings?tab=general");
}

static esp_err_t test_ring_handler(httpd_req_t *req)
{
    char body[64], lbuf[8] = {0}, sbuf[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", lbuf, sizeof(lbuf));
    form_field(body, "secs", sbuf, sizeof(sbuf));
    int line = atoi(lbuf);
    int secs = sbuf[0] ? atoi(sbuf) : 4;
    if (line < 0 || line >= AUDIO_NUM_LINES) line = 0;
    if (secs < 1) secs = 1;
    if (secs > 15) secs = 15;

    /* Never rings a lifted handset or a line mid-call (telephony_bell()
     * refuses): the bell would blast straight into someone's ear. A bench
     * test, so quiet hours don't apply. */
    esp_err_t err = telephony_bell(line, secs, false);
    if (err != ESP_OK) ESP_LOGI(TAG, "test ring line %d refused: %s", line, esp_err_to_name(err));
    return redirect_to(req, "/settings?tab=diag");
}

/* POST /ring_freq -- line=N&hz=H[&json=1]. Saves a line's ring frequency and applies it. */
static esp_err_t ring_freq_handler(httpd_req_t *req)
{
    char body[64], lbuf[8] = {0}, hbuf[8] = {0}, jbuf[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", lbuf, sizeof(lbuf));
    form_field(body, "hz", hbuf, sizeof(hbuf));
    form_field(body, "json", jbuf, sizeof(jbuf));
    int line = atoi(lbuf), hz = atoi(hbuf);
    const uint8_t *list;
    int n = telephony_ring_test_freqs(&list);
    bool known = false;
    for (int i = 0; i < n; i++) known = known || list[i] == hz;
    if (line < 0 || line >= board_hw_config_get().num_lines || !known) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad line or frequency"); return ESP_OK;
    }
    esp_err_t err = board_ring_hz_set(line, (uint8_t)hz);
    if (err == ESP_OK) ag1170_set_ring_hz(line, (uint16_t)hz);
    if (jbuf[0]) { /* the Diagnostics ring test saves without leaving its page */
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, err == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false}");
    }
    return redirect_to(req, "/settings?tab=hardware");
}

/* POST /test/dtmf -- action=start&line=N, skip, stop, save (the finished test's
 * recommendation, for its line), or std&line=N (back to the standard limits). */
static esp_err_t test_dtmf_handler(httpd_req_t *req)
{
    char body[64], abuf[8] = {0}, lbuf[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "action", abuf, sizeof(abuf));
    form_field(body, "line", lbuf, sizeof(lbuf));
    int line = atoi(lbuf);
    esp_err_t err = ESP_OK;
    bool onhook = false;
    if (!strcmp(abuf, "start")) {
        err = telephony_dtmf_test_start(line);
        onhook = err == ESP_ERR_INVALID_STATE && telephony_state(line) == TEL_IDLE;
    } else if (!strcmp(abuf, "skip")) {
        telephony_dtmf_test_skip();
    } else if (!strcmp(abuf, "stop")) {
        telephony_dtmf_test_stop();
    } else if (!strcmp(abuf, "save")) {
        const dtmf_test_result_t *r = telephony_dtmf_test_result();
        err = r ? telephony_dtmf_tuning_set(telephony_dtmf_test_status().line, &r->recommended) : ESP_ERR_INVALID_STATE;
    } else if (!strcmp(abuf, "std")) {
        err = telephony_dtmf_tuning_set(line, NULL);
    } else {
        err = ESP_ERR_INVALID_ARG;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, err == ESP_OK ? "{\"ok\":true}" :
                              err == ESP_ERR_NO_MEM ? "{\"ok\":false,\"reason\":\"mem\"}" :
                              onhook ? "{\"ok\":false,\"reason\":\"onhook\"}" : "{\"ok\":false,\"reason\":\"busy\"}");
}

static esp_err_t dtmf_test_json_handler(httpd_req_t *req)
{
    static const char *const STATES[] = { "idle", "running", "analyzing", "done", "stopped" };
    static const char *const PHASES[] = { "noise", "release", "press", "hold", "hold" };
    static const char *const VERDICTS[] = { "good", "tuned", "partial", "none" };
    telephony_dtmf_test_status_t st = telephony_dtmf_test_status();
    const dtmf_tuning_t std = DTMF_TUNING_DEFAULT;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", STATES[st.state]);
    cJSON_AddNumberToObject(root, "line", st.line);
    cJSON *tuned = cJSON_AddArrayToObject(root, "tuned");
    for (int l = 0; l < board_hw_config_get().num_lines; l++) {
        dtmf_tuning_t t = telephony_dtmf_tuning(l);
        cJSON_AddItemToArray(tuned, cJSON_CreateBool(memcmp(&t, &std, sizeof(t)) != 0));
    }
    if (st.state == TEL_DTMF_TEST_RUNNING) {
        char key[2] = { st.key, 0 };
        cJSON_AddStringToObject(root, "key", key);
        cJSON_AddStringToObject(root, "phase", PHASES[st.phase]);
        cJSON_AddNumberToObject(root, "step", st.idx + 1);
        cJSON_AddNumberToObject(root, "total", st.total);
    }
    const dtmf_test_result_t *r = telephony_dtmf_test_result();
    if (r) {
        dtmf_tuning_t cur = telephony_dtmf_tuning(st.line);
        cJSON_AddStringToObject(root, "verdict", VERDICTS[r->verdict]);
        cJSON_AddBoolToObject(root, "clipped", r->clipped);
        cJSON_AddBoolToObject(root, "report", st.report_saved);
        cJSON_AddBoolToObject(root, "can_save", memcmp(&r->recommended, &cur, sizeof(cur)) != 0);
        cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);
        cJSON *keys = cJSON_AddArrayToObject(root, "keys");
        for (int k = 0; k < DTMF_TEST_KEYS; k++) {
            const dtmf_test_key_result_t *kr = &r->keys[k];
            char s[2] = { kr->key, 0 }, h[2] = { kr->heard, 0 }, se[2] = { kr->sent, 0 };
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "k", s);
            cJSON_AddStringToObject(o, "h", h);
            cJSON_AddStringToObject(o, "s", se);
            cJSON_AddNumberToObject(o, "n", kr->n);
            cJSON_AddNumberToObject(o, "std", kr->pass_std);
            cJSON_AddNumberToObject(o, "rec", kr->pass_rec);
            cJSON_AddNumberToObject(o, "tw", kr->twist_db10);
            cJSON_AddItemToArray(keys, o);
        }
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, text ? text : "{}");
    free(text);
    return err;
}

/* POST /test/pulse -- action=start&line=N, skip, stop, save (the finished test's
 * recommendation, for its line), or std&line=N (back to the standard limits). */
static esp_err_t test_pulse_handler(httpd_req_t *req)
{
    char body[64], abuf[8] = {0}, lbuf[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "action", abuf, sizeof(abuf));
    form_field(body, "line", lbuf, sizeof(lbuf));
    int line = atoi(lbuf);
    esp_err_t err = ESP_OK;
    bool onhook = false;
    if (!strcmp(abuf, "start")) {
        err = telephony_pulse_test_start(line);
        onhook = err == ESP_ERR_INVALID_STATE && telephony_state(line) == TEL_IDLE;
    } else if (!strcmp(abuf, "skip")) {
        telephony_pulse_test_skip();
    } else if (!strcmp(abuf, "stop")) {
        telephony_pulse_test_stop();
    } else if (!strcmp(abuf, "save")) {
        const pulse_test_result_t *r = telephony_pulse_test_result();
        err = r ? telephony_pulse_timing_set(telephony_pulse_test_status().line, &r->recommended) : ESP_ERR_INVALID_STATE;
    } else if (!strcmp(abuf, "std")) {
        err = telephony_pulse_timing_set(line, NULL);
    } else {
        err = ESP_ERR_INVALID_ARG;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, err == ESP_OK ? "{\"ok\":true}" :
                              err == ESP_ERR_NO_MEM ? "{\"ok\":false,\"reason\":\"mem\"}" :
                              onhook ? "{\"ok\":false,\"reason\":\"onhook\"}" : "{\"ok\":false,\"reason\":\"busy\"}");
}

static cJSON *pulse_timing_json(const pulse_timing_t *t)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "min", t->min_ms);
    cJSON_AddNumberToObject(o, "max", t->max_ms);
    cJSON_AddNumberToObject(o, "gap", t->gap_ms);
    return o;
}

static esp_err_t pulse_test_json_handler(httpd_req_t *req)
{
    static const char *const STATES[] = { "idle", "running", "done", "stopped" };
    static const char *const VERDICTS[] = { "good", "tuned", "slow", "unclear" };
    telephony_pulse_test_status_t st = telephony_pulse_test_status();
    const pulse_timing_t std = PULSE_TIMING_DEFAULT;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", STATES[st.state]);
    cJSON_AddNumberToObject(root, "line", st.line);
    cJSON *tuned = cJSON_AddArrayToObject(root, "tuned"), *lim = cJSON_AddArrayToObject(root, "lim");
    for (int l = 0; l < board_hw_config_get().num_lines; l++) {
        pulse_timing_t t = ag1170_pulse_timing(l);
        cJSON_AddItemToArray(tuned, cJSON_CreateBool(memcmp(&t, &std, sizeof(t)) != 0));
        cJSON_AddItemToArray(lim, pulse_timing_json(&t));
    }
    if (st.state == TEL_PULSE_TEST_RUNNING) {
        cJSON_AddNumberToObject(root, "digit", st.digit);
        cJSON_AddNumberToObject(root, "step", st.idx + 1);
        cJSON_AddNumberToObject(root, "total", st.total);
    }
    const pulse_test_result_t *r = telephony_pulse_test_result();
    if (r) {
        pulse_timing_t cur = ag1170_pulse_timing(st.line);
        cJSON_AddStringToObject(root, "verdict", VERDICTS[r->verdict]);
        cJSON_AddBoolToObject(root, "can_save", r->verdict != PULSE_VERDICT_UNCLEAR &&
                                                memcmp(&r->recommended, &cur, sizeof(cur)) != 0);
        cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);
        cJSON_AddNumberToObject(root, "good", r->good_steps);
        cJSON_AddNumberToObject(root, "bmin", r->break_min);
        cJSON_AddNumberToObject(root, "bmax", r->break_max);
        cJSON_AddNumberToObject(root, "bavg", r->break_avg);
        cJSON_AddNumberToObject(root, "mmin", r->make_min);
        cJSON_AddNumberToObject(root, "mmax", r->make_max);
        cJSON_AddNumberToObject(root, "mavg", r->make_avg);
        cJSON_AddNumberToObject(root, "bounce", r->bounce_max);
        cJSON_AddNumberToObject(root, "pps", r->pps10);
        cJSON_AddNumberToObject(root, "pct", r->break_pct);
        cJSON_AddItemToObject(root, "cur", pulse_timing_json(&r->current));
        cJSON_AddItemToObject(root, "rec", pulse_timing_json(&r->recommended));
        cJSON *steps = cJSON_AddArrayToObject(root, "steps");
        for (int k = 0; k < PULSE_TEST_STEPS; k++) {
            const pulse_test_step_result_t *sr = &r->steps[k];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "d", sr->digit);
            cJSON_AddNumberToObject(o, "n", sr->breaks);
            cJSON_AddBoolToObject(o, "ok", sr->good);
            cJSON_AddNumberToObject(o, "cur", sr->count_cur);
            cJSON_AddNumberToObject(o, "rec", sr->count_rec);
            cJSON_AddNumberToObject(o, "bmin", sr->good ? sr->break_min : 0);
            cJSON_AddNumberToObject(o, "bmax", sr->break_max);
            cJSON_AddItemToArray(steps, o);
        }
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, text ? text : "{}");
    free(text);
    return err;
}

static esp_err_t dtmf_report_handler(httpd_req_t *req)
{
    storage_reader_t rd;
    if (storage_read_open(telephony_dtmf_test_report_name(), &rd) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no report yet: run the touch-tone test");
        return ESP_OK;
    }
    char *chunk = malloc(1024);
    if (!chunk) {
        storage_read_close(&rd);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"dtmf_report.txt\"");
    size_t n;
    while ((n = storage_read_chunk(&rd, chunk, 1024)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, n) != ESP_OK) break;
    }
    storage_read_close(&rd);
    free(chunk);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* POST /test/ring_freq -- line=N&hz=H (hz 0 steps through them all), or stop=1. */
static esp_err_t test_ring_freq_handler(httpd_req_t *req)
{
    char body[64], lbuf[8] = {0}, hbuf[8] = {0}, sbuf[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", lbuf, sizeof(lbuf));
    form_field(body, "hz", hbuf, sizeof(hbuf));
    form_field(body, "stop", sbuf, sizeof(sbuf));
    esp_err_t err = ESP_OK;
    if (sbuf[0]) telephony_ring_test_stop();
    else         err = telephony_ring_test_start(atoi(lbuf), atoi(hbuf));
    if (err != ESP_OK) ESP_LOGI(TAG, "ring frequency test refused: %s", esp_err_to_name(err));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, err == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false}");
}

static esp_err_t ring_test_json_handler(httpd_req_t *req)
{
    telephony_ring_test_status_t s = telephony_ring_test_status();
    char json[96];
    snprintf(json, sizeof(json), "{\"active\":%s,\"ringing\":%s,\"sweep\":%s,\"hz\":%d,\"step\":%d,\"steps\":%d}",
             s.active ? "true" : "false", s.ringing ? "true" : "false", s.sweep ? "true" : "false",
             s.hz, s.step, s.steps);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/* ---- Payphone tab (payphone.h; experimental) ---- */

static const int PP_CENTS[PAYPHONE_COINS] = { 5, 10, 25 };

/* Coin board bring-up: docs/hardware-coin-board.md section 9's first
 * power-up, one row per step, each judged live from /api/payphone. */
static int append_coinboard_bringup_card(char *buf, size_t cap, int off)
{
    coinboard_cfg_t b = coinboard_cfg();
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"cbbring\"><h2>Coin Return board bring-up</h2>" LIVE_BOX("cb", "Update automatically")
        "<p class=\"hint\">For a newly built Coin Return board: work down the steps in order and fix each "
        "one before going on. Start with <b>J14 off</b> and <b>no coin relay</b> connected. "
        "Step 1 works without ticking \"A Coin Return board is connected\"; the rest need it. "
        "<span class=\"warn-text\">From step 4 on the board makes high voltage: read the "
        "<a href=\"https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md"
        "#safety-first-high-voltage\" target=\"_blank\" rel=\"noopener\">safety notes</a> first.</span></p>"
        "%s"
        "<label style=\"display:block;margin:10px 0\"><input type=\"checkbox\" id=\"cbbench\"%s> <b>Bench test mode</b>: "
        "ignore the normal phone settings while testing. The relay never fires by itself, whatever a coin or a call "
        "does, so a shorted coin switch or a lifted handset can't fire it. The test buttons below always work.</label>"
        "<p class=\"hint\">Turn it off when the phone is ready to run for real: the relay then fires as set under "
        "What happens to the coins (Settings pane).</p>"
        "<p id=\"cblive\" class=\"hint\">Now: &hellip;</p>"
        "<details style=\"margin:10px 0\"><summary><b>Check the 3.3 V and ground wires first</b> "
        "(the cause of most odd behaviour)</summary>"
        "<p class=\"hint\">U1 and U4 run from <b>VIO</b>, the 3.3 V on pin 4 of the cable, and share its "
        "ground. A marginal VIO or GND wire still lets them answer on I2C, so a good Check in step 1 "
        "proves nothing. Measure <b>VIO to GND at the Coin Return board's J6 (or J1) pins 4 and 1</b> while the HV "
        "test runs: it should stay above 3.0 V and within 0.1 V of the main board's J11 pins 4 and 1. "
        "With the board unpowered, each of the five wires should read under 1 &Omega; end to end.</p>"
        "<table class=\"table\"><tr><th>What you see</th><th>Likely cause</th></tr>"
        "<tr><td>The log keeps saying \"Coin Return board stopped answering\" then \"answering\"; the I2C error "
        "count climbs</td><td>VIO or GND open or intermittent at a crimp or the JST</td></tr>"
        "<tr><td>\"The Coin Return board lost power\" or \"lost its settings\" when K1 clicks (Return) or when "
        "stage 1 starts</td><td>The supply sags under load: a thin or poorly crimped VIO, GND or 5 V wire, "
        "or a weak 3.3 V source on the main board</td></tr>"
        "<tr><td>The EN_HV LED blinks and goes out, and the HV test ends early</td><td>U1 reset, "
        "for the same reason</td></tr>"
        "<tr><td>The rail reads about 14 V when your meter says 19-20 V, and HV reads high (about 1.7 "
        "times)</td><td>U4 is running below its 2.0 V minimum, so its readings are wrong: VIO at U4 "
        "is too low</td></tr>"
        "<tr><td>VIO measures 0 V at the far end of the JST, but 3.3 V at the main board</td><td>A bad "
        "crimp or a pin not seated in the housing: re-crimp and tug each wire</td></tr>"
        "<tr><td>VIO is low (under about 3.0 V) even at the main board</td><td>The module's own 3.3 V "
        "regulator is the limit: a clone module's is smaller than the DevKitC-1's</td></tr></table></details>"
        "<table class=\"table bring\"><tr><th>Step</th><th>Do this</th><th>Result</th></tr>"
        "<tr><td>0. 3.3 V and ground</td><td>Nothing to do: the card watches the I2C error count while it "
        "is open. Run the other steps with it open, and measure VIO as above during step 4.</td>"
        "<td id=\"cbr0\">-</td></tr>"
        "<tr><td>1. On the bus</td><td>Connect the cable (J11 to the Coin Return board's J6 or J1). "
        "<button type=\"button\" id=\"cbprobe\">Check</button></td><td id=\"cbr1\">"
        "<span class=\"chip\">not checked</span></td></tr>"
        "<tr><td>2. Stage 1 output, off</td><td>Nothing to do. U4's AIN0 reads stage 1's output (the "
        "20 V rail). While stage 1 is off, the rail sits at the 5 V input less a diode, about 4.6-4.9 V, "
        "and HV a little lower. I2C works without the 5 V (U1 and U4 run from VIO), so this is what "
        "shows the 5 V wire is good.</td><td id=\"cbr2\">-</td></tr>"
        "<tr><td>3. Coin switches</td><td>Close each coin switch by hand (or short each J12 input to "
        "pin 1): each one goes green once it's been seen. "
        "<button type=\"button\" id=\"cbclear\">Clear</button></td><td id=\"cbr3\">-</td></tr>"
        "<tr><td>4. Stage 1 and stage 2</td><td>Shunts fitted <select id=\"cbsh\">"
        "<option value=\"19\">none, J14 off (19 V)</option><option value=\"52\">J14 (52 V)</option>"
        "<option value=\"60\">J14 + J9 (60 V)</option><option value=\"78\">J14 + J8 (78 V)</option>"
        "<option value=\"85\">J14 + J8 + J9 (85 V)</option><option value=\"87\">J14 + J7 (87 V)</option>"
        "<option value=\"94\">J14 + J7 + J9 (94 V)</option><option value=\"112\">J14 + J7 + J8 (112 V)</option>"
        "<option value=\"119\">J14 + J7 + J8 + J9 (119 V)</option></select> "
        "<button type=\"button\" class=\"cbt\" data-w=\"hv\">HV on for %d s</button><br>"
        "Turns on stage 1 (5 V to the 20 V rail) and stage 2 (the rail to HV on C1), and holds C1 "
        "charged for the full time without firing and without checks, so you can measure. With J14 off stage 2 doesn't switch, so HV is the rail less a "
        "diode (about 19 V). Do it first with J14 off, and check HV on C1 with a meter too.</td>"
        "<td id=\"cbr4\">-</td></tr>"
        "<tr><td>5. Firing, into a load</td><td>J14 off, a 100 &Omega; 5 W resistor (or a 12-24 V "
        "coil) across J11 pins 1 and 3: pulse <input type=\"number\" id=\"cbpulse\" min=\"20\" max=\"1000\" "
        "value=\"%u\" style=\"width:5em\"> ms "
        "<button type=\"button\" class=\"cbt\" data-w=\"collect\">Collect</button> "
        "<button type=\"button\" class=\"cbt\" data-w=\"return\">Return</button><br>"
        "Each should show a current (about 190 mA into 100 &Omega;) and the FIRE LED should "
        "blink; POL's LED is on for one of them.</td><td id=\"cbr5\">-</td></tr>"
        "<tr><td>6. Bleed-down</td><td>After step 4: HV should fall by itself, and the red D7 LED "
        "goes out below about 24 V (about 33 s from 119 V).</td><td id=\"cbr6\">-</td></tr>"
        "<tr><td>7. The coin relay</td><td>Connect the relay to J2 and fit J14 + J9 (60 V) to start. "
        "Collect and Return with the buttons in step 5 and watch the coin flap; the plot below shows the "
        "coil current. If it moves the wrong way, tick \"Collect and return are the wrong way round\" on the "
        "Settings pane's Coin Return board card. If it doesn't move all the way, go up a voltage before making the "
        "pulse longer: the first phone's relay needed 87 V (J14 + J7) with its levers attached, at 100 ms. "
        "A relay that switches itself off leaves its flap down after a fire and draws no current until a coin "
        "pushes it back up, so drop a coin (or lift the flap) between tests.</td><td>you judge it</td></tr>"
        "</table><div id=\"cbft\"></div></div>",
        b.enabled ? "" : "<p class=\"hint warn-text\">\"A Coin Return board is connected\" isn't ticked "
        "on the Settings tab's Coin Return board card: only step 1 runs until it is.</p>",
        b.auto_relay ? "" : " checked", CF_HVTEST_MS / 1000, (unsigned)b.pulse_ms);
    return appendf(buf, cap, off,
        "<script>(function(){var $=function(i){return document.getElementById(i);};"
        "function chip(c,t){return '<span class=\"chip '+c+'\">'+t+'</span>';}"
        "function V(mv){return mv<0?'-':(mv/1000).toFixed(1)+' V';}"
        "var post=function(u,b){return fetch(u,{method:'POST',redirect:'manual',"
        "headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b||''});};"
        "$('cbbench').onchange=function(){post('/coinboard_bench','bench='+(this.checked?1:0));};"
        "$('cbprobe').onclick=function(){$('cbr1').innerHTML=chip('','checking');"
        "fetch('/api/coinboard_probe').then(function(r){return r.json();}).then(function(j){"
        "$('cbr1').innerHTML=chip(j.io?'pass':'fail','U1 0x39 '+(j.io?'answers':'missing'))+' '+"
        "chip(j.adc?'pass':'warn','U4 0x48 '+(j.adc?'answers':'missing'))+"
        "(!j.io&&!j.adc?'<br>Nothing answers: check the cable, VIO (pin 4) and 5 V (pin 5).':'')+"
        "(j.io&&!j.adc?'<br>U4 is the ADS1115 module: without it nothing gets measured.':'');});};"
        "$('cbclear').onclick=function(){post('/coinboard_seen_clear');};"
        "document.querySelectorAll('#cbbring .cbt').forEach(function(b){b.onclick=function(){"
        "if(!confirm('The board makes high voltage for this. Keep clear of C1 and the relay wiring. Go on?'))return;"
        "post('/coinboard_test','what='+b.dataset.w+(b.dataset.w=='hv'?'':'&pulse='+$('cbpulse').value));};});"
        "var lastft='';"
        "function plot(d){var pts=d.ft.split(',').map(function(s){var a=s.split(':');return [+a[0]/10,+a[1],+a[2]/10];}),"
        "W=540,H=120,L=36,pul=d.ft_pulse||100,tmax=Math.max(pul*1.1,pts[pts.length-1][0]+4),"
        "imax=Math.max.apply(null,pts.map(function(p){return p[1];}).concat([10]))*1.15,"
        "hv=pts.filter(function(p){return p[2]>=0;}),hmax=Math.max.apply(null,hv.map(function(p){return p[2];}).concat([10]))*1.05,"
        "X=function(t){return L+t/tmax*(W-L-8);},Yi=function(i){return H-20-i/imax*(H-30);},Yh=function(v){return H-20-v/hmax*(H-30);},"
        "pk=0,tp=0,te=0;"
        "pts.forEach(function(p){if(p[1]>pk){pk=p[1];tp=p[0];}});"
        "pts.forEach(function(p){if(p[1]>=Math.max(8,pk*0.3))te=p[0];});"
        "var li=pts.map(function(p){return X(p[0]).toFixed(1)+','+Yi(p[1]).toFixed(1);}).join(' '),"
        "lh=hv.map(function(p){return X(p[0]).toFixed(1)+','+Yh(p[2]).toFixed(1);}).join(' '),"
        "svg='<svg viewBox=\"0 0 '+W+' '+H+'\" width=\"100%%\" style=\"max-width:600px\">'+"
        "'<line x1=\"'+L+'\" y1=\"'+(H-20)+'\" x2=\"'+(W-8)+'\" y2=\"'+(H-20)+'\" style=\"stroke:var(--border)\"/>'+"
        "'<line x1=\"'+X(pul).toFixed(1)+'\" y1=\"6\" x2=\"'+X(pul).toFixed(1)+'\" y2=\"'+(H-20)+'\" "
        "style=\"stroke:var(--red);stroke-dasharray:4 3\"/>'+"
        "(lh?'<polyline points=\"'+lh+'\" style=\"fill:none;stroke:var(--muted);stroke-width:1.5\"/>':'')+"
        "'<polyline points=\"'+li+'\" style=\"fill:none;stroke:var(--accent);stroke-width:2\"/>'+"
        "'<text x=\"2\" y=\"14\" style=\"fill:var(--accent);font-size:11px\">'+Math.round(imax/1.15)+' mA</text>'+"
        "'<text x=\"'+L+'\" y=\"'+(H-5)+'\" style=\"fill:var(--muted);font-size:11px\">0</text>'+"
        "'<text x=\"'+(X(pul)-4).toFixed(1)+'\" y=\"'+(H-5)+'\" style=\"fill:var(--red);font-size:11px\" text-anchor=\"end\">'+pul+' ms pulse ends</text>'+"
        "'</svg>';"
        "var h0=hv.length?hv[0][2]:0,h1=hv.length?Math.min.apply(null,hv.map(function(p){return p[2];})):0,"
        "want=+$('cbsh').value,"
        "warn=(h0>0&&Math.abs(h0-want)>want*0.08)?'<p class=\"hint warn-text\">HV was '+h0.toFixed(0)+' V at the start of the fire, "
        "but the shunts menu says '+want+' V. The board really is at about '+h0.toFixed(0)+' V: check which shunts are fitted "
        "(with J14: J7 should give 87 V, J8 78 V, J9 60 V).</p>':'';"
        "window.cbcsv='coin fire: '+(d.ft_what==1?'return':'collect')+', pulse '+pul+' ms, shunts menu '+want+' V, HV at start '+h0.toFixed(1)+' V\\n"
        "t_ms,mA,HV_V\\n'+pts.map(function(p){return p[0].toFixed(1)+','+p[1]+','+(p[2]<0?'':p[2].toFixed(1));}).join('\\n');"
        "$('cbft').innerHTML='<p class=\"hint\"><b>Coil current in the last '+(d.ft_what==1?'return':'collect')+'</b> "
        "(the bold line; the thin grey line is HV, red dashes mark the end of the '+pul+' ms pulse): peak '+pk+' mA at '+"
        "tp.toFixed(0)+' ms, above 30 percent of peak until about '+te.toFixed(0)+' ms'+"
        "(hv.length?'; HV went from '+h0.toFixed(0)+' V down to '+h1.toFixed(0)+' V':'')+'.</p>'+warn+svg+"
        "'<p><button type=\"button\" id=\"cbcopy\">Copy data</button> <span id=\"cbcopied\" class=\"hint\"></span></p>';}"
        "$('cbft').onclick=function(e){if(!e.target||e.target.id!='cbcopy'||!window.cbcsv)return;var t=window.cbcsv,"
        "done=function(){$('cbcopied').textContent='Copied '+t.split('\\n').length+' lines.';},"
        "fb=function(){var a=document.createElement('textarea');a.value=t;a.style.position='fixed';a.style.opacity='0';"
        "document.body.appendChild(a);a.select();try{document.execCommand('copy');}catch(x){}document.body.removeChild(a);done();};"
        "if(navigator.clipboard&&window.isSecureContext)navigator.clipboard.writeText(t).then(done,fb);else fb();};"
        "var lastHv=-1,fall=0,e0=null;"
        "function tick(f){if(tick.b||(!f&&(document.hidden||!cbOn())))return;tick.b=1;fetch('/api/payphone').then(function(r){return r.json();})"
        ".then(function(j){var d=j.board;if(!d)return;"
        "var bus=function(){return !d.sda||!d.scl?'<br>I2C lines at the main board: SDA '+(d.sda?'high':'LOW')+', SCL '+(d.scl?'high':'LOW')+'. A line held LOW means something on the Coin Return board or its cable is pulling it down: unplug the cable at J11 and see if it goes high.':'<br>Both I2C lines are idle (high), so nothing is answering: check VIO, GND, SDA and SCL at the JST.';};"
        "if(!d.enabled)$('cbr0').innerHTML=chip('','not enabled');else if(!d.io_ok)$('cbr0').innerHTML=chip('fail','not answering')+bus();"
        "if(!d.enabled||!d.io_ok){['cbr2','cbr3','cbr4','cbr5','cbr6'].forEach(function(i){"
        "$(i).innerHTML=chip('',d.enabled?'board not answering':'not enabled');});return;}"
        "var idle=d.state=='idle';"
        "if(e0===null)e0=d.bus_errors;"
        "var de=d.bus_errors-e0,tot=' (total '+d.bus_errors+', chip resets '+d.chip_resets+')';"
        "$('cbr0').innerHTML=!d.io_ok?chip('fail','not answering')+bus():"
        "de>0?chip('warn',de+' I2C errors since you opened this page')+tot+'<br>Check the VIO and GND wires at the JST first.':"
        "chip('pass','no I2C errors since you opened this page')+tot;"
        "$('cblive').innerHTML='Now: stage 1 (20 V rail) <b>'+V(d.rail_mv)+'</b>, stage 2 (HV on C1) <b>'+V(d.hv_mv)+'</b>, coil '+(d.i_ma<0?'-':d.i_ma+' mA')+', relay '+d.state+(d.adc_ok?'':' (U4 not answering: nothing measured)');"
        "if(!d.adc_ok)$('cbr2').innerHTML=chip('warn','no ADC');"
        "else if(!idle)$('cbr2').innerHTML=chip('','busy: '+d.state);"
        "else if(d.rail_mv>=6000)$('cbr2').innerHTML=chip('','settling')+' rail '+V(d.rail_mv)+': still holding the last test\\'s charge, which drains over a minute or so. If it never comes down, stage 1 is running with EN_HV off (Q1?).';"
        "else{var ok=d.rail_mv>3500&&d.rail_mv<5500;$('cbr2').innerHTML=chip(ok?'pass':'fail','rail '+V(d.rail_mv))+' HV '+V(d.hv_mv)+"
        "(d.hv_mv>d.rail_mv+2000?' '+chip('warn','C1 still charged'):'')+"
        "(d.rail_mv>=0&&d.rail_mv<=3500?'<br>No 5 V coming through: check F1, the 5 V wire and stage 1\\'s diode.':'');}"
        "var n=['coin 4','quarter','dime','nickel'],h='';[3,2,1,0].forEach(function(i){"
        "var q=d.ins&&d.ins[i]?d.ins[i]:[0,0,0],cls=d.stuck>>i&1?'fail':q[0]?'pass':q[1]?'warn':d.seen>>i&1?'warn':'';"
        "h+=chip(cls,n[i]+': '+q[0]+' counted'+(q[1]?', '+q[1]+' too short':'')+(q[2]>0?', up to '+q[2]+' ms':'')+(d.closed>>i&1?' (closed now)':''))+' ';});"
        "$('cbr3').innerHTML=h+((d.seen&14)==14?'<br>'+chip('pass','all three coins seen'):'')+"
        "'<br><small>\"too short\" = the switch closed for under about 3 ms, too brief to count; none at all = the board never saw it close.</small>';"
        "var exp=+$('cbsh').value*1000,pr=d.peak_rail_mv,ph=d.peak_hv_mv,r4='';"
        "if(d.doing=='HV test'||d.last_what=='HV test'){"
        "var rok=pr>17000&&pr<23000,hok=ph>exp*0.88&&ph<exp*1.12;"
        "r4=(idle?'':chip('','running'))+chip(rok?'pass':'fail','stage 1: rail '+V(pr)+' (want 20)')+' '+chip(hok?'pass':'fail','stage 2: HV '+V(ph)+' (want '+(exp/1000)+')');"
        "if(!rok&&pr>=0&&pr<6000)r4+='<br>Stage 1 never started: U2, Q1, L1, or EN_HV (its LED should light).';"
        "else if(rok&&!hok&&exp>19000&&ph<pr)r4+='<br>Stage 2 didn\\'t boost: is J14 fitted? Then U3, Q6, L2.';"
        "if(idle&&d.res=='fault')r4+='<br>'+d.result;}"
        "if(r4&&d.trace&&d.trace.length){var tr=d.trace,st=Math.max(1,Math.floor(tr.length/16)),rs=[],hs=[];"
        "for(var k=0;k<tr.length;k+=st){rs.push(tr[k][0]<0?'-':(tr[k][0]/10).toFixed(0));hs.push(tr[k][1]<0?'-':(tr[k][1]/10).toFixed(0));}"
        "r4+='<br><small>every '+(d.trace_ms*st)+' ms from the start: rail '+rs.join(' ')+' V; HV '+hs.join(' ')+' V</small>';}"
        "$('cbr4').innerHTML=r4||'-';"
        "if(d.last_what=='collect'||d.last_what=='return'){var f=d.res=='fired';"
        "$('cbr5').innerHTML=chip(f?'pass':(d.res=='unmeasured'?'warn':'fail'),d.last_what+': '+(f?'current flowed':d.res))+' peak '+(d.peak_i_ma<0?'-':d.peak_i_ma+' mA')+"
        "(d.res=='no_current'?'<br>No current. With the real relay this usually means its lever is still down: the relay\\'s own contact stays open until the lever is reset, so it cannot fire again. Lift the lever and try again. With a test load instead, check it is on J11 pins 1 and 3, then Q3 and R26.':'');}"
        "if(idle&&d.hv_mv>=0){if(lastHv>=0&&d.hv_mv<lastHv-200)fall++;else if(d.hv_mv>=lastHv)fall=0;"
        "$('cbr6').innerHTML='HV '+V(d.hv_mv)+(d.hv_mv<=d.rail_mv+1000?' '+chip('pass','back to the idle level'):fall>2?' '+chip('pass','falling'):'');}"
        "if(d.ft&&d.ft!==lastft&&d.ft.length){lastft=d.ft;try{plot(d);}catch(e){}}"
        "lastHv=d.hv_mv;}).catch(function(){}).then(function(){tick.b=0;});}"
        "var cbOn=arLiveBox('cb',tick);tick(1);setInterval(function(){tick();},1000);})();</script>");
}

/* Phone type (payphone_types.h): housing, then what's inside, then what that means and the settings
 * it uses. The two menus are filled by script from the same table, so the second lists only the
 * insides found in the chosen housing. */
static int append_payphone_type_card(char *buf, size_t cap, int off, const payphone_cfg_t *c)
{
    coinboard_cfg_t b = coinboard_cfg();
    const pp_housing_info_t *h = pp_housing_info(c->housing);
    const pp_inside_info_t *in = pp_inside_info(c->inside);
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"pptype\"><h2>Phone type</h2>"
        "<p class=\"hint\">Pick the payphone, then what handles its coins: the settings it needs are filled in "
        "for you, and the cards that don't apply are hidden. The housing alone doesn't decide it (a Quadrum is "
        "only a case); what's inside does. <a href=\"https://telesfor.org/payphones/doku.php?id=smart\" "
        "target=\"_blank\" rel=\"noopener\">telesfor.org's payphone wiki</a> helps identify a phone.</p>"
        "<form method=\"POST\" action=\"/payphone_type\" class=\"settings-form\" onsubmit=\"var e=this.elements.cb;"
        "if(e&&e.checked&&!%s&&!confirm('The Coin Return board makes up to 119 V DC and can injure or kill. Only enable it "
        "if you have experience with high-voltage electronics and have read the safety documentation. Enable it?'))"
        "return false;return true\">"
        "<label>1. Housing <select name=\"housing\" id=\"pph\"><option value=\"0\">choose&hellip;</option>",
        b.enabled ? "true" : "false");
    for (int i = 1; i < PP_HOUSING_N; i++) {
        const pp_housing_info_t *hi = pp_housing_info(i);
        off = appendf(buf, cap, off, "<option value=\"%d\"%s>%s%s%s%s</option>", i, i == c->housing ? " selected" : "",
                      hi->name, hi->made[0] ? " (" : "", hi->made, hi->made[0] ? ")" : "");
    }
    off = appendf(buf, cap, off,
        "</select></label><p class=\"hint\" id=\"pphab\"></p>"
        "<label>2. What handles the coins <select name=\"inside\" id=\"ppi\"></select></label>"
        "<p class=\"hint\" id=\"ppiab\"></p>"
        "<label id=\"ppcb\"><input type=\"checkbox\" name=\"cb\" value=\"1\"%s> A Coin Return board (coins and relay) is installed "
        "(<a href=\"https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md\" "
        "target=\"_blank\" rel=\"noopener\">the Coin Return board</a>)</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Use these settings</button></div></form>",
        b.enabled ? " checked" : "");

    /* What the saved choice means */
    if (h && in) {
        char e1[640], e2[640];
        off = appendf(buf, cap, off, "<table class=\"table\"><tr><th colspan=\"2\">For this phone</th></tr>");
        html_escape(h->dial, e1, sizeof(e1));
        html_escape(h->ring, e2, sizeof(e2));
        off = appendf(buf, cap, off, "<tr><td>Dialing</td><td>%s</td></tr><tr><td>Ringing</td><td>%s</td></tr>", e1, e2);
        html_escape(in->coins, e1, sizeof(e1));
        html_escape(in->relay, e2, sizeof(e2));
        off = appendf(buf, cap, off, "<tr><td>Coins</td><td>%s</td></tr><tr><td>Coin relay</td><td>%s</td></tr>", e1, e2);
        if (in->coinboard || in->board_optional)
            off = appendf(buf, cap, off, "<tr><td>Coin Return board</td><td>%s: %s</td></tr>",
                          in->coinboard ? "needed" : "optional",
                          b.enabled ? "<span class=\"chip pass\">installed</span> (live readings and tests on the "
                                      "<a href=\"/settings?tab=payphone&amp;sub=bringup\">Bring-up</a> pane)"
                                    : "<span class=\"chip\">not installed</span>");
        const pp_known_t *k = pp_known(c->housing, c->inside);
        if (k) {
            html_escape(k->phone, e1, sizeof(e1));
            html_escape(k->notes, e2, sizeof(e2));
            off = appendf(buf, cap, off,
                "<tr><td>Measured on</td><td>%s: relay pulse %u ms, swap %s, shunts <b>%s</b> (set on the coin "
                "board itself). %s</td></tr>",
                e1, (unsigned)k->pulse_ms, k->swap < 0 ? "not settled (check the direction on the Bring-up pane)" :
                k->swap ? "on" : "off", k->hv, e2);
        }
        if (in->tone_detect >= 0)
            off = appendf(buf, cap, off, "<tr><td>Set by this choice</td><td>coin tones %s, coin required %s%s</td></tr>",
                          in->tone_detect ? "on" : "off", in->coin_required ? "on" : "off",
                          k ? (k->swap >= 0 ? ", and the Coin Return board's pulse and swap as measured" : ", and the Coin Return board's pulse as measured") : "");
        if (in->tested)
            off = appendf(buf, cap, off, "<tr><td>Status</td><td><span class=\"chip pass\">tested</span> on one "
                          "phone (%s); other phones haven't been tried</td></tr>",
                          c->inside == PP_INSIDE_BELLS ? "a Western Electric 233" : "the GTE / Quadrum style set");
        else if (c->inside != PP_INSIDE_MANUAL)
            off = appendf(buf, cap, off, "<tr><td>Status</td><td><span class=\"chip warn\">untested</span> "
                          "no phone has been tried with this yet, so expect to adjust it</td></tr>");
        off = appendf(buf, cap, off, "</table>");
        if (in->cards == 0)
            off = appendf(buf, cap, off, "<p class=\"hint\">Nothing else on this tab applies to this phone; the "
                          "payphone features can stay off.</p>");
    } else {
        off = appendf(buf, cap, off, "<p class=\"hint\">No phone type chosen yet: every setting shows below.</p>");
    }

    /* The table for the menus */
    off = appendf(buf, cap, off, "<script>(function(){var H=[null");
    for (int i = 1; i < PP_HOUSING_N; i++) {
        const pp_housing_info_t *hi = pp_housing_info(i);
        char ea[640];
        js_escape(hi->about, ea, sizeof(ea));
        off = appendf(buf, cap, off, ",{a:'%s',i:[", ea);
        for (int k = 0; k < PP_INSIDE_N && hi->insides[k]; k++)
            off = appendf(buf, cap, off, "%s%d", k ? "," : "", hi->insides[k]);
        off = appendf(buf, cap, off, "]}");
    }
    off = appendf(buf, cap, off, "],I=[null");
    for (int i = 1; i < PP_INSIDE_N; i++) {
        const pp_inside_info_t *ii = pp_inside_info(i);
        char en[160], ea[640];
        js_escape(ii->name, en, sizeof(en));
        js_escape(ii->about, ea, sizeof(ea));
        off = appendf(buf, cap, off, ",{n:'%s',a:'%s',b:%d,t:%d}", en, ea, ii->coinboard ? 2 : ii->board_optional ? 1 : 0,
                      (ii->tested || i == PP_INSIDE_MANUAL) ? 1 : 0);   /* "not sure" has nothing to test */
    }
    return appendf(buf, cap, off,
        "],cur=%d,$=function(i){return document.getElementById(i);};"
        "function fill(){var h=+$('pph').value,s=$('ppi'),keep=+s.value||cur;s.innerHTML='';"
        "$('pphab').textContent=h?H[h].a:'';"
        "(h?H[h].i:[]).forEach(function(k,n){var o=document.createElement('option');o.value=k;"
        "o.textContent=I[k].n+(n==0?' (usual)':'')+(I[k].t?'':' - untested');if(k==keep)o.selected=true;s.appendChild(o);});"
        "s.disabled=!h;inside();}"
        "function inside(){var k=+$('ppi').value;$('ppiab').textContent=k?I[k].a:'';"
        "$('ppcb').style.display=k&&I[k].b?'':'none';}"
        "$('pph').onchange=function(){cur=0;fill();};$('ppi').onchange=inside;fill();})();</script></div>",
        c->inside);
}

/* Is `line` chosen as a payphone? As payphone_on_line(), but also while the feature is off. */
static bool pp_line_chosen(const payphone_cfg_t *c, int line)
{
    return board_hw_config_get().num_lines < 2 || ((c->line_mask >> line) & 1);
}

/* The coin board serves one line: if that line isn't a payphone, move it to the one that is. */
static void pp_coinboard_follow_line(const payphone_cfg_t *c)
{
    coinboard_cfg_t b = coinboard_cfg();
    if (board_hw_config_get().num_lines < 2 || pp_line_chosen(c, b.line)) return;
    b.line = pp_line_chosen(c, 0) ? 0 : 1;
    coinboard_cfg_set(&b);
}

static int append_payphone_tab(char *buf, size_t cap, int off, const char *sub)
{
    payphone_cfg_t c = payphone_cfg();
    off = append_feature_bar(buf, cap, off, "Payphone", c.enabled, "/payphone_enable",
        "<b>Experimental.</b> For a phone in a payphone: asks for a coin before a call, plays a "
        "message after each coin, keeps a coin count, and can hear the coin tones an older payphone "
        "sends. With the Coin Return board it reads the phone's coin switches and collects or returns the "
        "coins; that has been tested on one payphone so far. Turning it off keeps the settings below.");
    if (!c.enabled) return off;

    /* Three panes, so the page stays short: the settings, the coin count and log,
     * and the coin board's bring-up. Only the one asked for is built. sub=all is the
     * Settings pane with every card, including those the phone type hides. */
    bool all = !strcmp(sub, "all");
    int pane = !strcmp(sub, "log") ? 1 : !strcmp(sub, "bringup") ? 2 : 0;
    static const char *const PANES[][2] = { { "settings", "Settings" }, { "log", "Log" }, { "bringup", "Bring-up" } };
    off = appendf(buf, cap, off, "<nav class=\"settings-tabs sub-tabs\">");
    for (int i = 0; i < 3; i++)
        off = appendf(buf, cap, off, "<a class=\"tab-btn%s\" href=\"/settings?tab=payphone&amp;sub=%s\">%s</a>",
                      i == pane ? " active" : "", PANES[i][0], PANES[i][1]);
    off = appendf(buf, cap, off, "</nav>");

    int nlines = board_hw_config_get().num_lines;
    if (nlines < 1) nlines = 1;

    if (pane == 0) {
    if (nlines > 1) {
        bool p0 = pp_line_chosen(&c, 0), p1 = pp_line_chosen(&c, 1);
        off = appendf(buf, cap, off,
            "<div class=\"card wide\"><h2>Which line is the payphone?</h2>"
            "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"section\" value=\"line\">"
            "<label>Payphone <select name=\"lines\">"
            "<option value=\"1\"%s>Line 1</option><option value=\"2\"%s>Line 2</option>"
            "<option value=\"3\"%s>Both lines</option></select></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>"
            "<p class=\"hint\">The other line is an ordinary phone: no coins asked for, and none listened "
            "for. The settings below apply to the payphone.</p></div>",
            p0 && !p1 ? " selected" : "", p1 && !p0 ? " selected" : "", p0 && p1 ? " selected" : "");
    }
    off = append_payphone_type_card(buf, cap, off, &c);
    /* The cards this phone type uses. The coin board card also shows whenever a board is
     * enabled, and for "not sure" (where it has its own enable box). */
    uint8_t show = all ? PP_CARD_ALL : pp_cards(c.housing, c.inside);
    {
        bool manual = !pp_inside_info(c.inside) || c.inside == PP_INSIDE_MANUAL;
        if (!all && !manual && !coinboard_cfg().enabled) show &= (uint8_t)~PP_CARD_BOARD;
        static const char *const CARD_NAMES[] = { "Coin required", "Message after a coin", "Coin tones",
                                                  "Coin sounds", "What happens to the coins", "Coin Return board" };
        /* One line across the whole grid: as a grid item of its own it took a card's
         * place and left a gap beside the cards. */
        if (show != PP_CARD_ALL) {
            off = appendf(buf, cap, off, "<p class=\"hint\" style=\"grid-column:1/-1;margin:0\">Hidden for this phone type: ");
            for (int i = 0, n = 0; i < 6; i++)
                if (!(show & (1u << i))) off = appendf(buf, cap, off, "%s%s", n++ ? ", " : "", CARD_NAMES[i]);
            off = appendf(buf, cap, off, ". <a href=\"/settings?tab=payphone&amp;sub=all\">Show all settings</a></p>");
        } else if (all) {
            off = appendf(buf, cap, off, "<p class=\"hint\" style=\"grid-column:1/-1;margin:0\">Showing every "
                          "setting. <a href=\"/settings?tab=payphone\">Show only this phone's</a></p>");
        }
    }
    if (show & PP_CARD_REQUIRED) {
    /* Coin required */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Coin required</h2>"
        "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"section\" value=\"req\">"
        "<label><input type=\"checkbox\" name=\"coin_required\" value=\"1\"%s> "
        "Ask for a coin before a call</label>"
        "<label>Price of a call, cents <input type=\"number\" name=\"price\" min=\"1\" max=\"500\" "
        "value=\"%u\"></label>"
        "<label>Repeat the message every <input type=\"number\" name=\"repeat\" min=\"2\" "
        "max=\"60\" value=\"%u\"> seconds</label>"
        "<label><input type=\"checkbox\" name=\"codes_free\" value=\"1\"%s> "
        "Every dial code is free (or tick the ones that are, in the Free column of the Dial Codes tab)</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\">Lifting the handset plays the message below instead of dial tone "
        "until the coins add up to the price. Calls (the other line, VoIP, Bluetooth, other "
        "boards) always need the credit, and use it up when they're placed. Credit is cleared "
        "when the handset goes down.</p>",
        c.coin_required ? " checked" : "", (unsigned)c.price_cents, (unsigned)c.repeat_s,
        c.codes_free ? " checked" : "");
    off = append_prompt_field(buf, cap, off, PAYPHONE_DEPOSIT_CLIP,
                              "Please deposit 10 cents for your call.");
    off = appendf(buf, cap, off, "</div>");
    }

    if (show & PP_CARD_MESSAGE) {
    /* Messages after a coin */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Message after a coin</h2>"
        "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"section\" value=\"msg\">"
        "<label><input type=\"checkbox\" name=\"coin_msg\" value=\"1\"%s> "
        "Play a message after each coin</label>",
        c.coin_msg ? " checked" : "");
    {
        storage_entry_t *names = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
        off = appendf(buf, cap, off, "<datalist id=\"ppfiles\">");
        if (names) {
            size_t nn = storage_list(names, STORAGE_LIST_MAX);
            size_t nb = storage_list_bundled(names + nn, STORAGE_LIST_MAX - nn);
            for (size_t i = 0; i < nn + nb; i++) {
                if (!is_wav_name(names[i].name) && !is_mp3_name(names[i].name)) continue;
                bool dup = false;
                for (size_t k = 0; k < i && !dup; k++) dup = strcmp(names[k].name, names[i].name) == 0;
                if (dup) continue;
                char en[STORAGE_MAX_NAME * 6];
                html_escape(names[i].name, en, sizeof(en));
                off = appendf(buf, cap, off, "<option value=\"%s\">", en);
            }
            free(names);
        }
        off = appendf(buf, cap, off, "</datalist>");
    }
    for (int i = 0; i < PAYPHONE_COINS; i++) {
        char ev[PAYPHONE_CLIP_MAX * 6];
        html_escape(c.coin_clip[i], ev, sizeof(ev));
        off = appendf(buf, cap, off,
            "<label>%d c coin plays <input name=\"clip%d\" list=\"ppfiles\" maxlength=\"%d\" "
            "value=\"%s\" placeholder=\"the message below\"></label>",
            PP_CENTS[i], i, PAYPHONE_CLIP_MAX - 1, ev);
    }
    off = appendf(buf, cap, off,
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\">A coin with no clip of its own plays the general message at the bottom. "
        "A message plays only while the handset is up and the line is waiting for a coin or on dial "
        "tone, not during dialing or a call, so lift the handset to hear it. What each coin says "
        "is edited in the Coin sounds card below.</p>");
    off = appendf(buf, cap, off, "<h3>Any other coin: <code>" PAYPHONE_THANKS_CLIP "</code></h3>");
    off = append_prompt_field_rows(buf, cap, off, PAYPHONE_THANKS_CLIP, "Thank you.", 2);
    off = appendf(buf, cap, off, "</div>");
    }

    if (show & PP_CARD_TONES) {
    /* Coin tones */
    bool bells = payphone_bells();
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>%s%s</h2>"
        "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"section\" value=\"tones\">"
        "<label><input type=\"checkbox\" name=\"tone_detect\" value=\"1\"%s> "
        "%s</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\">%s</p></div>",
        bells ? "Coin bells" : "Coin tones", bells ? "" : " <span class=\"chip warn\">untested</span>", c.tone_detect ? " checked" : "",
        bells ? "Listen for the coins' bell and gong on the line" : "Listen for coin tones on the line",
        bells ?
        "Hears the coins strike the phone's own bell and gong at dial tone or while it asks for coins (not during a "
        "call): one ding for a nickel, two "
        "for a dime, the gong for a quarter. Leave about two seconds between coins. Drop a few of each and "
        "watch the log." :
        "A payphone with a working totalizer sends a tone down the line for "
        "each coin: 1700 and 2200 Hz together, one beep for a nickel, two for a dime, five "
        "short ones for a quarter. This hears them at dial tone or while it asks for coins, not during a call. Many phones "
        "converted for home use don't send them any more; drop a coin and watch the log. "
        "Tones it hears but can't place show in the log as not recognized.");
    }

    /* What each coin says: one row, one column per coin */
    if (show & PP_CARD_SOUNDS) {
        static const struct { const char *clip, *text, *label; } coin_say[] = {
            { PAYPHONE_NICKEL_CLIP,  "Feed me.",   "5 c (nickel)" },
            { PAYPHONE_DIME_CLIP,    "Yum yum.",   "10 c (dime)" },
            { PAYPHONE_QUARTER_CLIP, "Thank you.", "25 c (quarter)" },
        };
        off = appendf(buf, cap, off,
            "<div class=\"card wide\"><h2>Coin sounds</h2>"
            "<p class=\"hint\">What the phone says for each coin. Edit a phrase and save it; the command under "
            "each box then makes the audio.</p>"
            "<div class=\"threecols\">");
        for (size_t k = 0; k < sizeof(coin_say) / sizeof(coin_say[0]); k++) {
            off = appendf(buf, cap, off, "<div><h3>%s</h3><p class=\"hint\"><code>%s</code></p>",
                          coin_say[k].label, coin_say[k].clip);
            off = append_prompt_field_rows(buf, cap, off, coin_say[k].clip, coin_say[k].text, 2);
            off = appendf(buf, cap, off, "</div>");
        }
        off = appendf(buf, cap, off, "</div></div>");
    }

    /* What happens to the coins */
    if (show & PP_CARD_COINS)
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>What happens to the coins</h2>"
        "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"section\" value=\"coins\">"
        "<label>Coins dropped during a pickup <select name=\"coin_mode\">"
        "<option value=\"0\"%s>are collected when the call is answered</option>"
        "<option value=\"1\"%s>are held until the handset goes down</option>"
        "<option value=\"2\"%s>are collected as each one drops</option></select></label>"
        "<label>If the handset goes down without an answered call, the coins are <select name=\"unanswered\">"
        "<option value=\"0\"%s>returned</option>"
        "<option value=\"2\"%s>collected if one of the board's codes was used, else returned</option>"
        "<option value=\"1\"%s>collected</option></select></label>"
        "<label>Hold at most <input type=\"number\" name=\"limit\" min=\"0\" max=\"%d\" value=\"%u\" "
        "style=\"width:4.5em\"> coins (0 = no limit); at that many they are <select name=\"limit_action\">"
        "<option value=\"0\"%s>returned</option><option value=\"1\"%s>collected</option></select> at once</label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\"><b>Answered</b> means a call this phone placed was picked up. When the handset "
        "goes down, held coins are collected if a call was answered, and otherwise returned or collected "
        "as chosen above: a wrong number, no answer or a busy line is not an answered call, and nor are the "
        "board's own codes, like 314 (the middle choice charges for those, unless the code is ticked Free). A coin dropped "
        "with the handset down is always returned at once. Whether the Coin Return board really fires its relay "
        "is Bench test mode on the Bring-up pane: with that on, this only "
        "decides what the log says.</p></div>",
        c.coin_mode == PAYPHONE_COINS_ON_ANSWER ? " selected" : "",
        c.coin_mode == PAYPHONE_COINS_AT_HANGUP ? " selected" : "",
        c.coin_mode == PAYPHONE_COINS_IMMEDIATE ? " selected" : "",
        c.unanswered_collect == PAYPHONE_UNANSWERED_RETURN ? " selected" : "",
        c.unanswered_collect == PAYPHONE_UNANSWERED_CODES ? " selected" : "",
        c.unanswered_collect == PAYPHONE_UNANSWERED_COLLECT ? " selected" : "",
        PAYPHONE_COIN_LIMIT_MAX, (unsigned)c.coin_limit,
        c.limit_collect ? "" : " selected", c.limit_collect ? " selected" : "");

    /* Collect and return method */
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Collect and return</h2>"
        "<form method=\"POST\" action=\"/payphone_set\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"section\" value=\"relay\">"
        "<label>Method <select name=\"relay_method\">"
        "<option value=\"0\"%s>None</option>"
        "<option value=\"1\"%s>Green box tones</option>"
        "<option value=\"2\"%s>Coin Return board</option>"
        "<option value=\"3\"%s>Both (tones + board)</option>"
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
        "</form>"
        "<p class=\"hint\">"
        "<b>None:</b> coins are counted and logged but not collected or returned.<br>"
        "<b>Green box tones:</b> sends 2200+2600 Hz tone bursts down the phone line. "
        "Works with older phones (~1950s&ndash;1980s) whose totalizer has an intact tone decoder. "
        "No extra hardware &mdash; just tip and ring. One burst = collect, two = return.<br>"
        "<b>Coin Return board:</b> fires the coin relay electrically over I2C. Works with any phone. "
        "Requires the Coin Return board connected to J11.<br>"
        "<b>Both:</b> sends green box tones and fires the Coin Return board.</p>"
        "<p class=\"hint\"><b>Which phones use which method?</b> "
        "Three-slot phones (WE 233G) and early single-slot phones respond to green box tones. "
        "ACTS-era single-slot phones (WE 1D, 1D2) need the Coin Return board for DC voltage control; "
        "try &ldquo;Both&rdquo; to see if the phone also responds to tones. "
        "COCOT phones (Protel, Elcotel) need their controller bypassed. "
        "A phone with no coin mechanism needs &ldquo;None.&rdquo;</p>"
        "</div>",
        c.relay_method == 0 ? " selected" : "",
        c.relay_method == 1 ? " selected" : "",
        c.relay_method == 2 ? " selected" : "",
        c.relay_method == 3 ? " selected" : "");

    /* Coin board */
    if (show & PP_CARD_BOARD) {
        coinboard_cfg_t b = coinboard_cfg();
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>Coin Return board</h2>"
            "<p class=\"warn-text\"><b>Danger, high voltage:</b> the Coin Return board makes up to 119 V DC "
            "and can injure or kill. Only use it if you have experience with high-voltage "
            "electronics, and read the <a href=\"https://github.com/InaccurateLabs/Coin-Return/blob/main/"
            "docs/hardware-coin-board.md#safety-first-high-voltage\" target=\"_blank\" "
            "rel=\"noopener\">safety documentation</a> first.</p>"
            "<p class=\"hint\">It reads the phone's coin switches and fires its coin relay to collect or "
            "return the coins, over I2C (0x39 and 0x48). The <b>Bring-up</b> pane, next to Settings, walks "
            "through a new board, and a phone it hasn't met, step by step.</p>"
            "<form method=\"POST\" action=\"/coinboard_set\" class=\"settings-form\" "
            "onsubmit=\"var e=this.elements.enabled;if(e&&e.checked&&!%s)return confirm("
            "'The Coin Return board makes up to 119 V DC and can injure or kill. Only enable it if you "
            "have experience with high-voltage electronics and have read the safety "
            "documentation. Enable it?');return true\">"
            "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> "
            "A Coin Return board is connected</label>",
            b.enabled ? "true" : "false", b.enabled ? " checked" : "");
        if (nlines > 1) {
            off = appendf(buf, cap, off,
                "<label>On line <select name=\"line\"><option value=\"0\"%s%s>0</option>"
                "<option value=\"1\"%s%s>1</option></select></label>",
                b.line == 0 ? " selected" : "", pp_line_chosen(&c, 0) ? "" : " disabled",
                b.line == 1 ? " selected" : "", pp_line_chosen(&c, 1) ? "" : " disabled");
        } else {
            off = appendf(buf, cap, off, "<input type=\"hidden\" name=\"line\" value=\"0\">");
        }
        off = appendf(buf, cap, off,
            "<label><input type=\"checkbox\" name=\"swap\" value=\"1\"%s> "
            "Collect and return are the wrong way round (swap them)</label>"
            "<label>Relay pulse, ms <input type=\"number\" name=\"pulse\" min=\"%d\" max=\"%d\" "
            "value=\"%u\"></label>"
            "<label>Coin 4 input is worth, cents (0: not a coin, just logged) "
            "<input type=\"number\" name=\"coin4\" min=\"0\" max=\"100\" value=\"%u\"></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div>"
            "</form>",
            b.swap ? " checked" : "",
            CF_PULSE_MIN_MS, CF_PULSE_MAX_MS, (unsigned)b.pulse_ms, (unsigned)b.coin4_cents);
        off = appendf(buf, cap, off, b.auto_relay ?
            "<p class=\"hint\">The relay fires by itself as set under What happens to the coins. "
            "Bench test mode (Bring-up tab) overrides that while you test.</p>" :
            "<p class=\"hint warn-text\"><b>Bench test mode is on</b> (Bring-up tab): the relay never fires by "
            "itself, whatever coins or calls do. Turn it off there when the phone is ready to run for real.</p>");
        if (b.enabled)
            off = appendf(buf, cap, off,
                "<p class=\"hint\">The live readings and the Collect, Return and HV test buttons are on the "
                "<a href=\"/settings?tab=payphone&amp;sub=bringup\">Bring-up</a> tab. Coins from its switches "
                "count on its line, and coin tones are ignored there (the switches see the same coins).</p>");
        off = appendf(buf, cap, off, "</div>");
    }

    }   /* pane 0 */

    if (pane == 1) {
    /* Coins: credit, counter, simulate, log */
    payphone_totals_t t = payphone_totals();
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Coins</h2>" LIVE_BOX("coins", "Update automatically")
        "<p id=\"ppcredit\">Credit now: ");
    for (int l = 0; l < nlines; l++)
        off = appendf(buf, cap, off, "%sline %d: <b>%d c</b>", l ? ", " : "", l + 1, telephony_credit(l));
    off = appendf(buf, cap, off,
        "</p><table class=\"mini\"><tr><th>Coin box</th><th>5 c</th><th>10 c</th><th>25 c</th>"
        "<th>Total</th></tr><tr><td>since the last reset</td><td>%lu</td><td>%lu</td><td>%lu</td>"
        "<td>$%lu.%02lu</td></tr></table>"
        "<form method=\"POST\" action=\"/payphone_reset\" class=\"settings-form\" "
        "onsubmit=\"return confirm('Reset the coin count to zero?')\">"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"danger\">Reset count "
        "(emptied the box)</button></div></form>",
        (unsigned long)t.count[0], (unsigned long)t.count[1], (unsigned long)t.count[2],
        (unsigned long)(t.cents / 100), (unsigned long)(t.cents % 100));
    for (int l = 0; l < nlines; l++) {
        if (!pp_line_chosen(&c, l)) continue;
        off = appendf(buf, cap, off,
            "<form method=\"POST\" action=\"/payphone_coin\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"line\" value=\"%d\">"
            "<div class=\"toolbar sub\">Simulate a coin on line %d (handset up): ", l, l + 1);
        for (int i = 0; i < PAYPHONE_COINS; i++)
            off = appendf(buf, cap, off,
                "<button type=\"submit\" name=\"cents\" value=\"%d\">%d c</button>",
                PP_CENTS[i], PP_CENTS[i]);
        off = appendf(buf, cap, off, "</div></form>");
    }
    off = appendf(buf, cap, off,
        "<h3>Log</h3><table class=\"mini\" id=\"pplog\"><tr><th>Time</th><th>Line</th>"
        "<th>Event</th></tr>");
    payphone_log_t *log = malloc(PAYPHONE_LOG_N * sizeof(payphone_log_t));
    size_t nlog = log ? payphone_log_list(log, PAYPHONE_LOG_N) : 0;
    for (size_t i = 0; i < nlog; i++) {
        char when[24], em[PAYPHONE_MSG_LEN * 6];
        if (log[i].when > 1700000000) {
            struct tm tm;
            localtime_r(&log[i].when, &tm);
            strftime(when, sizeof(when), "%m-%d %H:%M:%S", &tm);
        } else {
            snprintf(when, sizeof(when), "+%llds", (long long)(log[i].up_ms / 1000));
        }
        html_escape(log[i].msg, em, sizeof(em));
        char ln[8];
        if (log[i].line >= 0) snprintf(ln, sizeof(ln), "%d", log[i].line);
        else snprintf(ln, sizeof(ln), "-");
        off = appendf(buf, cap, off, "<tr><td>%s</td><td>%s</td><td>%s</td></tr>", when, ln, em);
    }
    free(log);
    if (nlog == 0)
        off = appendf(buf, cap, off, "<tr><td colspan=\"3\">No coins yet.</td></tr>");
    off = appendf(buf, cap, off,
        "</table><p class=\"hint\">Newest first, the last %d events, kept until a restart. "
        "Updates by itself.</p></div>"
        "<script>(function(){var t=document.getElementById('pplog'),c=document.getElementById('ppcredit');"
        "function esc(s){return String(s).replace(/[&<>\"]/g,function(x){return{'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;'}[x];});}"
        "function tick(f){if(tick.b||(!f&&(document.hidden||!lgOn())))return;tick.b=1;fetch('/api/payphone').then(function(r){return r.json();}).then(function(j){"
        "var h='<tr><th>Time</th><th>Line</th><th>Event</th></tr>';"
        "j.log.forEach(function(e){h+='<tr><td>'+esc(e.time)+'</td><td>'+(e.line<0?'-':e.line)+'</td><td>'+esc(e.msg)+'</td></tr>';});"
        "if(!j.log.length)h+='<tr><td colspan=\"3\">No coins yet.</td></tr>';t.innerHTML=h;"
        "c.innerHTML='Credit now: '+j.credit.map(function(v,i){return 'line '+(i+1)+': <b>'+v+' c</b>';}).join(', ');"
        "}).catch(function(){}).then(function(){tick.b=0;});}var lgOn=arLiveBox('coins',tick);setInterval(function(){tick();},2000);})();</script>",
        PAYPHONE_LOG_N);
    }   /* pane 1 */

    if (pane == 2) {
        off = append_coinboard_bringup_card(buf, cap, off);
        off = append_coin_capture_card(buf, cap, off);
    }
    return off;
}

static esp_err_t payphone_enable_handler(httpd_req_t *req)
{
    char body[64], en[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "enabled", en, sizeof(en));
    payphone_cfg_t c = payphone_cfg();
    c.enabled = en[0] == '1';
    payphone_cfg_set(&c);
    activity_log("Payphone features %s", c.enabled ? "on" : "off");
    return redirect_to(req, "/settings?tab=payphone");
}

/* POST /payphone_free_set -- code=<digits>&free=0|1: a dial code that needs no coin on a payphone. */
static esp_err_t payphone_free_set_handler(httpd_req_t *req)
{
    char body[96], code[24] = {0}, fr[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "code", code, sizeof(code));
    form_field(body, "free", fr, sizeof(fr));
    if (payphone_code_free_set(code, fr[0] == '1') != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad code or list full"); return ESP_OK;
    }
    activity_log("Payphone: dial %s is %s", code, fr[0] == '1' ? "free" : "no longer free");
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* One card's form at a time (section=line|req|msg|tones|coins|relay), so a card's unticked
 * boxes don't clear the other cards' settings. */
static esp_err_t payphone_set_handler(httpd_req_t *req)
{
    char body[512], sec[8] = {0}, v[PAYPHONE_CLIP_MAX * 3 + 1];
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "section", sec, sizeof(sec));
    payphone_cfg_t c = payphone_cfg();
#define PP_BOX(name) (v[0] = '\0', form_field(body, name, v, sizeof(v)), v[0] == '1')
    if (!strcmp(sec, "req")) {
        c.coin_required = PP_BOX("coin_required");
        c.codes_free = PP_BOX("codes_free");
        v[0] = '\0'; form_field(body, "price", v, sizeof(v));
        if (v[0]) c.price_cents = (uint16_t)atoi(v);
        v[0] = '\0'; form_field(body, "repeat", v, sizeof(v));
        if (v[0]) c.repeat_s = (uint8_t)atoi(v);
    } else if (!strcmp(sec, "msg")) {
        c.coin_msg = PP_BOX("coin_msg");
        for (int i = 0; i < PAYPHONE_COINS; i++) {
            char key[8];
            snprintf(key, sizeof(key), "clip%d", i);
            v[0] = '\0';
            form_field(body, key, v, sizeof(v));
            /* A file name only: no paths. */
            if (strchr(v, '/') || strchr(v, '\\')) v[0] = '\0';
            strncpy(c.coin_clip[i], v, PAYPHONE_CLIP_MAX - 1);
            c.coin_clip[i][PAYPHONE_CLIP_MAX - 1] = '\0';
        }
    } else if (!strcmp(sec, "tones")) {
        c.tone_detect = PP_BOX("tone_detect");
    } else if (!strcmp(sec, "coins")) {
        v[0] = '\0'; form_field(body, "coin_mode", v, sizeof(v));
        int m = atoi(v);
        c.coin_mode = (uint8_t)(m >= PAYPHONE_COINS_ON_ANSWER && m <= PAYPHONE_COINS_IMMEDIATE ? m : PAYPHONE_COINS_ON_ANSWER);
        v[0] = '\0'; form_field(body, "unanswered", v, sizeof(v));
        int ua = atoi(v);
        c.unanswered_collect = ua >= 0 && ua <= PAYPHONE_UNANSWERED_CODES ? (uint8_t)ua : PAYPHONE_UNANSWERED_RETURN;
        v[0] = '\0'; form_field(body, "limit", v, sizeof(v));
        if (v[0]) { int n = atoi(v); c.coin_limit = (uint8_t)(n < 0 ? 0 : n > PAYPHONE_COIN_LIMIT_MAX ? PAYPHONE_COIN_LIMIT_MAX : n); }
        v[0] = '\0'; form_field(body, "limit_action", v, sizeof(v));
        c.limit_collect = atoi(v) == 1;
    } else if (!strcmp(sec, "relay")) {
        v[0] = '\0'; form_field(body, "relay_method", v, sizeof(v));
        if (v[0]) c.relay_method = (uint8_t)atoi(v);
    } else if (!strcmp(sec, "line")) {
        v[0] = '\0'; form_field(body, "lines", v, sizeof(v));
        int m = atoi(v);
        if (m < 1 || m > 3) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "lines is 1 (line 0), 2 (line 1) or 3 (both)");
            return ESP_OK;
        }
        c.line_mask = m == 3 ? PAYPHONE_LINES_ALL : (uint8_t)m;
        activity_log("Payphone: %s", m == 3 ? "both lines" : m == 1 ? "line 1" : "line 2");
    }
#undef PP_BOX
    payphone_cfg_set(&c);
    if (!strcmp(sec, "line")) pp_coinboard_follow_line(&c);
    return redirect_to(req, "/settings?tab=payphone");
}

/* POST /payphone_type (housing, inside, cb): saves the phone type and applies the settings it implies
 * (payphone_types.h). "Not sure" changes nothing but the coin board's enable box. */
static esp_err_t payphone_type_handler(httpd_req_t *req)
{
    char body[96], v[8];
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
#define PT_FIELD(name) (v[0] = '\0', form_field(body, name, v, sizeof(v)), atoi(v))
    int housing = PT_FIELD("housing"), inside = PT_FIELD("inside");
    bool cb = PT_FIELD("cb") == 1;
#undef PT_FIELD
    if (!pp_housing_info(housing)) housing = inside = 0;
    else if (!pp_inside_fits(housing, inside)) inside = pp_inside_default(housing);

    payphone_cfg_t c = payphone_cfg();
    c.housing = (uint8_t)housing;
    c.inside = (uint8_t)inside;
    const pp_inside_info_t *in = pp_inside_info(inside);
    if (in && in->tone_detect >= 0) c.tone_detect = in->tone_detect;
    if (in && in->coin_required >= 0) c.coin_required = in->coin_required;
    payphone_cfg_set(&c);

    if (in) {
        coinboard_cfg_t b = coinboard_cfg();
        bool was = b.enabled;
        b.enabled = (in->coinboard || in->board_optional) && cb;
        const pp_known_t *k = pp_known(housing, inside);
        if (k) {
            if (k->swap >= 0) b.swap = k->swap;
            b.pulse_ms = k->pulse_ms;
        }
        coinboard_cfg_set(&b);
        if (b.enabled != was) activity_log("Coin Return board %s", b.enabled ? "enabled" : "disabled");
    }
    const pp_housing_info_t *h = pp_housing_info(housing);
    activity_log("Payphone type: %s, %s", h ? h->name : "not chosen", in ? in->name : "-");
    return redirect_to(req, "/settings?tab=payphone");
}

static esp_err_t payphone_coin_handler(httpd_req_t *req)
{
    char body[64], lbuf[8] = {0}, cbuf[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", lbuf, sizeof(lbuf));
    form_field(body, "cents", cbuf, sizeof(cbuf));
    esp_err_t err = telephony_coin_inject(atoi(lbuf), atoi(cbuf), PAYPHONE_SRC_SIM);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            err == ESP_ERR_INVALID_STATE ? "payphone features are off, or that line isn't the payphone" : "bad line or coin");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=payphone&sub=log");
}

static esp_err_t coinboard_set_handler(httpd_req_t *req)
{
    char body[256], v[8];
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    coinboard_cfg_t c = coinboard_cfg();
#define CB_FIELD(name) (v[0] = '\0', form_field(body, name, v, sizeof(v)), v)
    c.enabled = CB_FIELD("enabled")[0] == '1';
    c.swap = CB_FIELD("swap")[0] == '1';
    if (CB_FIELD("line")[0]) c.line = (uint8_t)atoi(v);
    if (CB_FIELD("pulse")[0]) c.pulse_ms = (uint16_t)atoi(v);
    if (CB_FIELD("coin4")[0]) c.coin4_cents = (uint8_t)atoi(v);
#undef CB_FIELD
    coinboard_cfg_set(&c);
    payphone_cfg_t pc = payphone_cfg();
    pp_coinboard_follow_line(&pc);
    activity_log("Coin Return board %s", c.enabled ? "enabled" : "disabled");
    return redirect_to(req, "/settings?tab=payphone");
}

/* Bench test mode (Bring-up pane): the relay never fires by itself. Stored as !auto_relay. */
static esp_err_t coinboard_bench_handler(httpd_req_t *req)
{
    char body[32], v[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "bench", v, sizeof(v));
    coinboard_cfg_t c = coinboard_cfg();
    c.auto_relay = v[0] != '1';
    coinboard_cfg_set(&c);
    activity_log("Coin Return board bench test mode %s", c.auto_relay ? "off: the relay fires as the coin settings say"
                                                                : "on: the relay never fires by itself");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{}");
}

static esp_err_t coinboard_test_handler(httpd_req_t *req)
{
    char body[96], w[12] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "what", w, sizeof(w));
    char pl[8] = {0};
    form_field(body, "pulse", pl, sizeof(pl));
    cf_what_t what = !strcmp(w, "collect") ? CF_COLLECT : !strcmp(w, "return") ? CF_RETURN :
                     !strcmp(w, "hv") ? CF_HV_TEST : (cf_what_t)-1;
    esp_err_t err = (pl[0] && (what == CF_COLLECT || what == CF_RETURN)) ? coinboard_test_pulse(what, (uint16_t)atoi(pl))
                                                                          : coinboard_test(what);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            err == ESP_ERR_INVALID_STATE ? "the Coin Return board isn't answering" : "unknown test");
        return ESP_OK;
    }
    activity_log("Coin Return board test: %s", coin_fire_what_name(what));
    return redirect_to(req, "/settings?tab=payphone");
}

/* GET /api/coinboard_probe: do the coin board's chips answer? (bring-up card, step 1) */
static esp_err_t coinboard_probe_handler(httpd_req_t *req)
{
    bool io, adc;
    coinboard_probe(&io, &adc);
    char out[48];
    snprintf(out, sizeof(out), "{\"io\":%s,\"adc\":%s}", io ? "true" : "false", adc ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t coinboard_seen_clear_handler(httpd_req_t *req)
{
    char body[16];
    read_form_body(req, body, sizeof(body));
    coinboard_seen_clear();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{}");
}

/* ---- Coin switch capture (coinboard.h): POST /coin_capture, GET /api/coin_capture ---- */

static esp_err_t coin_capture_post_handler(httpd_req_t *req)
{
    char body[64], a[8] = {0}, l[4] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "action", a, sizeof(a));
    form_field(body, "label", l, sizeof(l));
    bool ok = true;
    const char *msg = "";
    if (!strcmp(a, "start")) {
        if (coinboard_capture_start() != ESP_OK) {
            ok = false;
            msg = "Cannot start: the Coin Return board is not answering (tick A Coin Return board is connected on the Settings tab), "
                  "or a relay sequence or another capture is running.";
        }
    } else if (!strcmp(a, "mark")) {
        coinboard_capture_mark(atoi(l) + 1);
    } else if (!strcmp(a, "stop")) {
        coinboard_capture_stop();
    } else {
        ok = false;
        msg = "unknown action";
    }
    char out[240];
    snprintf(out, sizeof(out), "{\"ok\":%s,\"msg\":\"%s\"}", ok ? "true" : "false", msg);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* Streamed: up to 512 events don't fit a cJSON tree in this heap. */
static esp_err_t coin_capture_json_handler(httpd_req_t *req)
{
    coin_cap_info_t in;
    coinboard_capture_info(&in);
    coin_cap_ev_t *ev = malloc(COIN_CAP_MAX_EV * sizeof(*ev));
    int n = ev ? coinboard_capture_events(ev, COIN_CAP_MAX_EV) : 0;
    char b[320];
    httpd_resp_set_type(req, "application/json");
    int o = snprintf(b, sizeof(b),
        "{\"running\":%s,\"overflow\":%s,\"samples\":%u,\"errors\":%u,\"t_ms\":%u,\"gap_min\":%u,"
        "\"gap_avg\":%u,\"gap_max\":%u,\"khz\":%d,\"n\":%d,\"ev\":[",
        in.running ? "true" : "false", in.overflow ? "true" : "false", (unsigned)in.samples, (unsigned)in.errors,
        (unsigned)in.t_ms, (unsigned)in.gap_min_us, (unsigned)in.gap_avg_us, (unsigned)in.gap_max_us,
        in.bus_khz, n);
    httpd_resp_send_chunk(req, b, clamp_send_len(o, sizeof(b)));
    char c[16 * 28];
    for (int k = 0; k < n;) {
        o = 0;
        for (int j = 0; j < 16 && k < n; j++, k++)
            o = appendf(c, sizeof(c), o, "%s[%u,%u,%u]", k ? "," : "", (unsigned)ev[k].t_us, ev[k].bits, ev[k].mark);
        httpd_resp_send_chunk(req, c, clamp_send_len(o, sizeof(c)));
    }
    free(ev);
    httpd_resp_send_chunk(req, "]}", 2);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* The guided capture on the Bring-up pane: N coins of each kind, nickel then dime then quarter. */
static int append_coin_capture_card(char *buf, size_t cap, int off)
{
    return appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"cpcard\"><h2>Coin switch capture</h2>"
        "<p class=\"hint\">Measures how long each coin switch stays closed. While it runs, the board reads the four "
        "coin inputs as fast as the bus allows (every 0.2 ms) and records every change. Press Start, then drop the "
        "coins it asks for, one at a time and each all the way through: it moves on by itself once it has seen them. "
        "Nothing fires: the relay is locked out until it ends.</p>"
        "<div class=\"toolbar sub\"><label>Coins of each kind <select id=\"cpn\"><option>2</option><option selected>3</option>"
        "<option>4</option><option>5</option></select></label> "
        "<button type=\"button\" id=\"cpstart\" class=\"primary\">Start capture</button> "
        "<button type=\"button\" id=\"cpnext\" disabled>Skip to the next coin kind</button> "
        "<button type=\"button\" id=\"cpstop\" disabled>Stop</button></div>"
        "<p id=\"cpprompt\" class=\"hint\"></p><div id=\"cpres\"></div>"
        "<p class=\"hint\">The result stays on the board until the next capture (<code>/api/coin_capture</code>).</p></div>"
        "<script>(function(){var $=function(i){return document.getElementById(i);};"
        "var NAMES=['nickel','dime','quarter'],EXP=[3,2,1],COLS=[3,2,1,0],"
        "HEAD=['nickel input','dime input','quarter input','coin 4 input'],GAP=30,SETTLE=80,TIMEOUT=45,"
        "cur=-1,N=3,left=0,have=0,timer=null,busy=false;"
        "function chip(c,t){return '<span class=\"chip '+c+'\">'+t+'</span>';}"
        "function ms(x){return x<1?x.toFixed(2):x.toFixed(1);}"
        "function post(b){return fetch('/coin_capture',{method:'POST',headers:{'Content-Type':"
        "'application/x-www-form-urlencoded'},body:b}).then(function(r){return r.json();});}"
        "function btn(run){$('cpstart').disabled=run;$('cpnext').disabled=!run;$('cpstop').disabled=!run;$('cpn').disabled=run;}"
        "function parse(j){var cl=[0,1,2].map(function(){return [[],[],[],[]];}),closed=[0,0,0,0],st=[0,0,0,0],"
        "sw=[-1,-1,-1,-1],w=-1,last=0,i;"
        "j.ev.forEach(function(e){var t=e[0],b=e[1],m=e[2];last=t;if(m){w=(m>=1&&m<=3)?m-1:-1;return;}"
        "for(var i=0;i<4;i++){var c=!((b>>i)&1);"
        "if(c&&!closed[i]){closed[i]=1;st[i]=t;sw[i]=w;}"
        "else if(!c&&closed[i]){closed[i]=0;if(sw[i]>=0)cl[sw[i]][i].push([st[i],t]);}}});"
        "var now=j.running?j.t_ms*1000:last;"
        "for(i=0;i<4;i++)if(closed[i]&&sw[i]>=0)cl[sw[i]][i].push([st[i],now]);"
        "return {cl:cl,now:now};}"
        "function clusters(L){var out=[];L.forEach(function(c){var g=out.length?out[out.length-1]:null;"
        "if(g&&c[0]-g.end<GAP*1000){g.end=c[1];g.ws.push(c[1]-c[0]);}"
        "else out.push({start:c[0],end:c[1],ws:[c[1]-c[0]]});});return out;}"
        "function stats(a){if(!a.length)return '-';var mn=Math.min.apply(null,a),mx=Math.max.apply(null,a),"
        "av=a.reduce(function(s,x){return s+x;},0)/a.length;return ms(mn)+' / '+ms(av)+' / '+ms(mx);}"
        "function show(){$('cpprompt').innerHTML='<b>'+NAMES[cur].toUpperCase()+': drop coin '+Math.min(have+1,N)+' of '+N+"
        "' now.</b> '+have+' seen so far. '+left+' s left in this step.';}"
        "function advance(){if(busy)return;busy=true;cur++;if(cur>=3){finish();return;}"
        "post('action=mark&label='+cur).then(function(){left=TIMEOUT;have=0;busy=false;show();});}"
        "function finish(){if(timer){clearInterval(timer);timer=null;}btn(false);"
        "$('cpprompt').textContent='Finishing...';post('action=stop').then(function(){busy=false;setTimeout(result,300);});}"
        "function poll(){if(cur<0||cur>2||busy)return;fetch('/api/coin_capture').then(function(r){return r.json();})"
        ".then(function(j){if(cur<0||cur>2||busy)return;var p=parse(j),"
        "cs=clusters(p.cl[cur][EXP[cur]]).filter(function(g){return p.now-g.end>SETTLE*1000;});"
        "have=cs.length;if(have>=N)advance();else show();}).catch(function(){});}"
        "$('cpstart').onclick=function(){$('cpres').innerHTML='';N=+$('cpn').value;post('action=start').then(function(j){"
        "if(!j.ok){$('cpprompt').textContent=j.msg;return;}cur=-1;busy=false;btn(true);advance();"
        "timer=setInterval(function(){if(busy)return;left--;if(left<=0)advance();else{show();poll();}},1000);});};"
        "$('cpnext').onclick=function(){advance();};$('cpstop').onclick=function(){finish();};"
        "function result(){fetch('/api/coin_capture').then(function(r){return r.json();}).then(function(j){"
        "if(j.running){setTimeout(result,300);return;}var p=parse(j),h='<table class=\"table\"><tr><th>Coin</th>"
        "<th>Seen</th><th>Switch on-time, ms<br><small>min / avg / max</small></th>"
        "<th>Whole coin, ms<br><small>first to last contact</small></th><th>Board counts</th><th>Other inputs</th>"
        "<th>What it means</th></tr>',raw='',x;"
        "for(x=0;x<3;x++){var ex=EXP[x],L=p.cl[x][ex],cs=clusters(L),ws=L.map(function(c){return (c[1]-c[0])/1000;}),"
        "lens=cs.map(function(g){return (g.end-g.start)/1000;}),"
        "ok=cs.filter(function(g){return Math.max.apply(null,g.ws)/1000>=3;}).length,"
        "bounce=Math.max.apply(null,cs.map(function(g){return g.ws.length;}).concat([0])),"
        "other=[],v;"
        "COLS.forEach(function(i,k){if(i!=ex&&p.cl[x][i].length)other.push(HEAD[k]+': '+p.cl[x][i].length+'x');});"
        "if(!L.length)v=other.length?chip('fail','the coin closed another input: wires swapped?'):"
        "chip('fail','nothing reached the board');"
        "else if(ok==cs.length)v=chip('pass','every coin counts'+(bounce>1?' (contacts bounce, up to '+bounce+' closures a coin)':''));"
        "else v=chip('warn',ok+' of '+cs.length+' coins count: the shortest closure is '+ms(Math.min.apply(null,ws))+"
        "' ms, the board needs about 3 ms');"
        "h+='<tr><td><b>'+NAMES[x]+'</b></td><td>'+cs.length+' ('+L.length+' closures)</td><td>'+stats(ws)+'</td><td>'+"
        "stats(lens)+'</td><td>'+ok+' of '+cs.length+'</td><td>'+(other.join(', ')||'-')+'</td><td>'+v+'</td></tr>';"
        "raw+='<p class=\"hint\"><b>'+NAMES[x]+'</b> on-times: '+(ws.map(ms).join(', ')||'none')+' ms</p>';}"
        "h+='</table>'+raw+'<p class=\"hint\">Sampled '+j.samples+' times in '+(j.t_ms/1000).toFixed(1)+' s: every '+j.gap_avg+"
        "' us on average (at most '+j.gap_max+' us apart), bus '+j.khz+' kHz, '+j.errors+' read errors.'+"
        "(j.overflow?' The event buffer filled up.':'')+'</p>';"
        "$('cpres').innerHTML=h;$('cpprompt').textContent='Done. The result is below.';"
        "}).catch(function(){$('cpprompt').textContent='Could not read the result.';});}"
        "})();</script>");
}

static esp_err_t payphone_reset_handler(httpd_req_t *req)
{
    char body[16];
    read_form_body(req, body, sizeof(body));
    payphone_totals_reset();
    return redirect_to(req, "/settings?tab=payphone&sub=log");
}

/* GET /api/payphone: what the tab's log refreshes from, and for scripts. */
static esp_err_t payphone_json_handler(httpd_req_t *req)
{
    payphone_cfg_t c = payphone_cfg();
    payphone_totals_t t = payphone_totals();
    cJSON *root = cJSON_CreateObject();
    if (!root) { httpd_resp_send_500(req); return ESP_FAIL; }
    cJSON_AddBoolToObject(root, "enabled", c.enabled);
    cJSON_AddBoolToObject(root, "tone_detect", c.tone_detect);
    cJSON_AddBoolToObject(root, "coin_required", c.coin_required);
    cJSON_AddNumberToObject(root, "price_cents", c.price_cents);
    cJSON_AddNumberToObject(root, "housing", c.housing);   /* payphone_types.h; 0 = not chosen */
    cJSON_AddNumberToObject(root, "inside", c.inside);
    cJSON_AddNumberToObject(root, "relay_method", c.relay_method);
    int nlines = board_hw_config_get().num_lines;
    if (nlines < 1) nlines = 1;
    cJSON *pl = cJSON_AddArrayToObject(root, "lines");   /* the payphone lines */
    for (int l = 0; l < nlines; l++) if (pp_line_chosen(&c, l)) cJSON_AddItemToArray(pl, cJSON_CreateNumber(l));
    cJSON *cr = cJSON_AddArrayToObject(root, "credit");
    for (int l = 0; l < nlines; l++) cJSON_AddItemToArray(cr, cJSON_CreateNumber(telephony_credit(l)));
    cJSON *tot = cJSON_AddObjectToObject(root, "totals");
    cJSON_AddNumberToObject(tot, "nickels", t.count[0]);
    cJSON_AddNumberToObject(tot, "dimes", t.count[1]);
    cJSON_AddNumberToObject(tot, "quarters", t.count[2]);
    cJSON_AddNumberToObject(tot, "cents", t.cents);
    cJSON *arr = cJSON_AddArrayToObject(root, "log");
    payphone_log_t *log = malloc(PAYPHONE_LOG_N * sizeof(payphone_log_t));
    size_t nlog = log ? payphone_log_list(log, PAYPHONE_LOG_N) : 0;
    for (size_t i = 0; i < nlog; i++) {
        char when[24];
        if (log[i].when > 1700000000) {
            struct tm tm;
            localtime_r(&log[i].when, &tm);
            strftime(when, sizeof(when), "%m-%d %H:%M:%S", &tm);
        } else {
            snprintf(when, sizeof(when), "+%llds", (long long)(log[i].up_ms / 1000));
        }
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "time", when);
        cJSON_AddNumberToObject(e, "line", log[i].line);
        cJSON_AddStringToObject(e, "msg", log[i].msg);
        cJSON_AddItemToArray(arr, e);
    }
    free(log);
    {
        coinboard_status_t bs;
        coinboard_status(&bs);
        cJSON *b = cJSON_AddObjectToObject(root, "board");
        cJSON_AddBoolToObject(b, "enabled", bs.enabled);
        cJSON_AddBoolToObject(b, "active", bs.active);
        cJSON_AddBoolToObject(b, "io_ok", bs.io_ok);
        cJSON_AddBoolToObject(b, "adc_ok", bs.adc_ok);
        cJSON_AddNumberToObject(b, "line", coinboard_cfg().line);
        cJSON_AddNumberToObject(b, "input", bs.input);
        cJSON_AddNumberToObject(b, "output", bs.output);
        cJSON_AddNumberToObject(b, "closed", bs.closed);
        cJSON_AddNumberToObject(b, "stuck", bs.stuck);
        cJSON_AddNumberToObject(b, "rail_mv", bs.rail_mv);
        cJSON_AddNumberToObject(b, "hv_mv", bs.hv_mv);
        cJSON_AddNumberToObject(b, "i_ma", bs.i_ma);
        cJSON_AddNumberToObject(b, "ain3_mv", bs.ain3_mv);
        cJSON_AddStringToObject(b, "state", coin_fire_state_name(bs.state));
        cJSON_AddStringToObject(b, "doing", coin_fire_what_name(bs.doing));
        cJSON_AddStringToObject(b, "result", bs.result_msg);
        cJSON_AddNumberToObject(b, "coins", bs.coins);
        cJSON_AddNumberToObject(b, "fires", bs.fires);
        cJSON_AddNumberToObject(b, "bus_errors", bs.bus_errors);
        cJSON_AddNumberToObject(b, "chip_resets", bs.chip_resets);
        /* For the bring-up card */
        static const char *const RES[] = { "none", "fired", "no_current", "unmeasured", "hv_done", "fault" };
        cJSON_AddStringToObject(b, "res", (unsigned)bs.result < 6 ? RES[bs.result] : "?");
        cJSON_AddStringToObject(b, "last_what", bs.result == CF_RES_NONE ? "" : coin_fire_what_name(bs.last_what));
        cJSON_AddNumberToObject(b, "seen", bs.seen);
        cJSON_AddNumberToObject(b, "peak_rail_mv", bs.peak_rail_mv);
        cJSON_AddNumberToObject(b, "peak_hv_mv", bs.peak_hv_mv);
        cJSON_AddNumberToObject(b, "peak_i_ma", bs.peak_i_ma);
        coinboard_trace_pt_t tr[COINBOARD_TRACE_N];
        int tn = coinboard_trace(tr, COINBOARD_TRACE_N);
        cJSON *ta = cJSON_AddArrayToObject(b, "trace");   /* [rail_dv, hv_dv, i_ma] every trace_ms */
        for (int k = 0; k < tn; k++) {
            cJSON *pt = cJSON_CreateArray();
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(tr[k].rail_dv));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(tr[k].hv_dv));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(tr[k].i_ma));
            cJSON_AddItemToArray(ta, pt);
        }
        cJSON_AddNumberToObject(b, "trace_ms", COINBOARD_TRACE_MS);
        cJSON_AddBoolToObject(b, "bench", !coinboard_cfg().auto_relay);
        {   /* The last fire's coil current: "t_100us:mA:hv_dv,..." (a string: 200 points don't fit a cJSON tree) */
            coinboard_ft_pt_t ft[COINBOARD_FT_MAX];
            int fp = 0, fw = -1, fn = coinboard_fire_trace(ft, COINBOARD_FT_MAX, &fp, &fw);
            if (fn < 0) fn = 0;
            size_t fs_cap = (size_t)fn * 20 + 2;
            char *fs = malloc(fs_cap);
            if (fs) {
                size_t o = 0;
                fs[0] = '\0';
                for (int k = 0; k < fn && o < fs_cap - 1; k++) {
                    int r = snprintf(fs + o, fs_cap - o, "%s%u:%d:%d", k ? "," : "",
                                     (unsigned)ft[k].t_100us, ft[k].i_ma, ft[k].hv_dv);
                    if (r < 0) break;
                    if ((size_t)r >= fs_cap - o) { o = fs_cap - 1; break; }
                    o += (size_t)r;
                }
                cJSON_AddStringToObject(b, "ft", fs);
                free(fs);
            }
            cJSON_AddNumberToObject(b, "ft_pulse", fp);
            cJSON_AddNumberToObject(b, "ft_what", fw);
        }
        /* The I2C lines at the ESP32's pins: low means something is holding the line down. */
        cJSON_AddNumberToObject(b, "sda", gpio_get_level(BOARD_I2C_SDA));
        cJSON_AddNumberToObject(b, "scl", gpio_get_level(BOARD_I2C_SCL));
        cJSON *ia = cJSON_AddArrayToObject(b, "ins");   /* per input 0..3: [counted, too_short, max_ms] */
        for (int k = 0; k < 4; k++) {
            cJSON *pt = cJSON_CreateArray();
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(bs.in_counted[k]));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(bs.in_short[k]));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(bs.in_max_ms[k]));
            cJSON_AddItemToArray(ia, pt);
        }
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, out);
    free(out);
    return r;
}

static esp_err_t test_progress_handler(httpd_req_t *req)
{
    char body[64], lbuf[8] = {0}, tbuf[16] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", lbuf, sizeof(lbuf));
    form_field(body, "tone", tbuf, sizeof(tbuf));
    int line = atoi(lbuf);
    if (line < 0 || line >= AUDIO_NUM_LINES) line = 0;
    if      (!strcmp(tbuf, "dial"))     audio_tx_tone(line, TONE_DIAL);
    else if (!strcmp(tbuf, "ringback")) audio_tx_tone(line, TONE_RINGBACK);
    else if (!strcmp(tbuf, "busy"))     audio_tx_tone(line, TONE_BUSY);
    else if (!strcmp(tbuf, "reorder"))  audio_tx_tone(line, TONE_REORDER);
    else                                audio_tx_silence(line);
    return redirect_to(req, "/settings?tab=diag");
}

static esp_err_t test_mode_handler(httpd_req_t *req)
{
    char body[64], on[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "on", on, sizeof(on));
    telephony_test_set_enabled(on[0] == '1');
    /* Redirect so a browser form lands back on the tab; a host harness
     * ignores the redirect and confirms via GET /api/status (test_mode). */
    return redirect_to(req, "/settings?tab=diag");
}

/* POST /test/loopback  body on=0|1 -- audio TX->RX digital loopback. */
static esp_err_t test_loopback_handler(httpd_req_t *req)
{
    char body[64], on[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "on", on, sizeof(on));
    audio_set_test_loopback(on[0] == '1');
    return redirect_to(req, "/settings?tab=diag");
}

/* POST /test/tone  body line=N&hz=N&ms=N -- play a single-frequency burst
 * out that line's earpiece (audio_tx_burst(), the same call bringup.c's
 * console `tone` command and the off-hook alert/AEC bring-up sweeps use --
 * see append_diag_tab()'s doc comment). Amplitude fixed at 0.6, matching
 * cmd_tone()'s own default -- not exposed as a field, one less way to
 * accidentally drive the amp too hard from a web form. Clamped server-side
 * (not just via the <input min/max>, which a direct POST bypasses) since
 * this actually drives real hardware for real time. */
static esp_err_t test_tone_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, hz_s[16] = {0}, hz2_s[16] = {0}, ms_s[16] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "hz", hz_s, sizeof(hz_s));
    form_field(body, "hz2", hz2_s, sizeof(hz2_s));
    form_field(body, "ms", ms_s, sizeof(ms_s));

    int line = line_s[0] ? (int)strtol(line_s, NULL, 10) : 0;
    float hz = hz_s[0] ? strtof(hz_s, NULL) : 1000.0f;
    long ms = ms_s[0] ? strtol(ms_s, NULL, 10) : 1000;
    if (line < 0 || line >= board_hw_config_get().num_lines) line = 0;
    if (hz < 20.0f) hz = 20.0f;
    if (hz > 20000.0f) hz = 20000.0f;
    if (ms < 50) ms = 50;
    if (ms > 5000) ms = 5000;

    audio_tx_burst(line, hz, hz2_s[0] ? strtof(hz2_s, NULL) : 0.0f, 0.6f, (uint32_t)ms);
    return redirect_to(req, "/settings?tab=diag");
}

/* Defined further down (used there for upload conversion); forward-declared
 * here so test_mic_record_handler() can reuse the exact same WAV-header
 * logic instead of a third copy of it. */
static void wr_u32le(uint8_t *p, uint32_t v);
static void build_wav_header(uint8_t *h, uint32_t rate, uint32_t data_bytes);

/* POST /test/mic_record  body line=N&secs=N -- captures `secs` seconds of
 * raw uplink PCM (audio_rx_read(), engine rate) to "diag_mic_test_l<N>.wav"
 * via the same write-header/patch-sizes-after pattern used for uploads
 * above (build_wav_header()/wr_u32le()) -- blocks the request for the
 * capture duration, same tradeoff AEC's Measure button already makes for a
 * ~2s blocking read; this just has a longer, explicit, user-chosen cap
 * (8s) instead of a fixed short one. 4KB read chunks so a slow/failed
 * storage write can't build up an unbounded in-RAM buffer for a card-free
 * board's larger internal-flash writes. */
static esp_err_t test_mic_record_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, secs_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "secs", secs_s, sizeof(secs_s));

    int line = line_s[0] ? (int)strtol(line_s, NULL, 10) : 0;
    long secs = secs_s[0] ? strtol(secs_s, NULL, 10) : 3;
    if (line < 0 || line >= board_hw_config_get().num_lines) line = 0;
    if (secs < 1) secs = 1;
    if (secs > 8) secs = 8;

    uint32_t rate = audio_sample_rate();
    uint32_t total_samples = (uint32_t)secs * rate;
    char fname[32];
    snprintf(fname, sizeof(fname), "diag_mic_test_l%d.wav", line);

    storage_writer_t w;
    if (storage_write_begin_local(fname, 44 + (size_t)total_samples * 2, &w) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "couldn't open storage for writing");
        return ESP_OK;
    }
    uint8_t hdr[44];
    build_wav_header(hdr, rate, total_samples * 2);
    storage_write_chunk(&w, hdr, sizeof(hdr));

    int16_t chunk[2048];
    uint32_t remaining = total_samples;
    while (remaining > 0) {
        size_t want = remaining < (sizeof(chunk) / sizeof(chunk[0])) ? remaining : (sizeof(chunk) / sizeof(chunk[0]));
        size_t got = audio_rx_read(line, chunk, want, 1000);
        if (got == 0) break; /* timed out -- write whatever we already have rather than hang */
        storage_write_chunk(&w, chunk, got * 2);
        remaining -= (uint32_t)got;
    }
    storage_write_end(&w);

    uint32_t actual_samples = total_samples - remaining;
    uint8_t sz[4];
    wr_u32le(sz, 36 + actual_samples * 2); storage_patch(fname, 4, sz, 4);
    wr_u32le(sz, actual_samples * 2);      storage_patch(fname, 40, sz, 4);

    activity_log("Line %d: mic test recording (%lds)", line + 1, secs);
    return redirect_to(req, "/settings?tab=diag");
}

/* POST /test/inject  body type=offhook|onhook|digit & line=N [& digit=D]
 * -- simulate a handset event (requires test mode on). */
static esp_err_t test_inject_handler(httpd_req_t *req)
{
    char body[96], type[12] = {0}, line_s[8] = {0}, digit_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "type", type, sizeof(type));
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "digit", digit_s, sizeof(digit_s));
    int line = line_s[0] ? atoi(line_s) : 0;

    esp_err_t err;
    if (strcmp(type, "offhook") == 0)      err = telephony_test_hook(line, true);
    else if (strcmp(type, "onhook") == 0)  err = telephony_test_hook(line, false);
    else if (strcmp(type, "digit") == 0)   err = telephony_test_digit(line, digit_s[0]);
    else { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "type must be offhook|onhook|digit"); return ESP_OK; }

    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "test mode is off (POST /test/mode on=1 first)");
    } else if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad line/digit");
    } else {
        httpd_resp_sendstr(req, "ok\n");
    }
    return ESP_OK;
}

/* POST /test/record  body ms=N & line=N -- starts an ordinary rec_* mic
 * (uplink) capture, the same recorder_start() the answering machine uses,
 * visible on the Recordings tab when done. Added for testing the Bluetooth
 * companion's analog bridge (see archive/BLUETOOTH_AUDIO_UPGRADE.md):
 * whatever a paired phone sends over HFP downlink and the ESP32 drives onto
 * the line via its DAC lands at the same SLIC tap this line's own mic input
 * reads from, so this is a way to capture that without a physical handset
 * or fighting the bringup console's serial flakiness (see
 * firmware/README.md's bring-up notes) over USB. Requires test mode on,
 * same as /test/inject. */
static esp_err_t test_record_handler(httpd_req_t *req)
{
    char body[64], ms_s[8] = {0}, line_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    if (!telephony_test_enabled()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "test mode is off (POST /test/mode on=1 first)");
        return ESP_OK;
    }
    form_field(body, "ms", ms_s, sizeof(ms_s));
    form_field(body, "line", line_s, sizeof(line_s));
    int ms = ms_s[0] ? atoi(ms_s) : 5000;
    int line = line_s[0] ? atoi(line_s) : 0;
    if (ms <= 0 || ms > 60000 || line < 0 || line > 1) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad ms (1-60000) or line (0-1)"); return ESP_OK;
    }
    char name[STORAGE_MAX_NAME];
    /* Spelled "line%d", not "l%d" -- the old "rec_l0_..." shape elsewhere
     * in the codebase reads as the digits "10" at a glance, not "line 0"
     * (see telephony.c's rec_name_timestamped()); this diagnostic-only
     * endpoint keeps a line disambiguator (unlike the user-facing 211/
     * voicemail names, it's genuinely useful here since either line can be
     * captured on demand), just spelled unambiguously. */
    snprintf(name, sizeof(name), "rec_test_line%d_%lu.wav", line,
             (unsigned long)(esp_timer_get_time() / 1000000));
    esp_err_t err = recorder_start(line, name, (uint32_t)ms, 0, NULL, NULL);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err)); return ESP_OK;
    }
    char resp[STORAGE_MAX_NAME + 16];
    snprintf(resp, sizeof(resp), "started %s\n", name);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* POST /test/sd -- run the microSD write/read/verify self-test, mounting
 * first if needed. Plain-text result the DVT harness greps for "ok"
 * (verify.py's t_sd) -- keep that substring in both outcomes' text if
 * editing this. */
/* Shared by both /test/sd (plain-text, DVT harness) and /sd_selftest_ui
 * (redirects back to Settings -> Storage) -- mounts if needed, runs the
 * test, and updates s_sd_selftest_result either way so the Storage tab's
 * card-info card reflects it on next render regardless of which caller
 * asked for it. */
static esp_err_t run_sd_selftest(void)
{
    if (!sdcard_mounted()) sdcard_init();
    if (!sdcard_mounted()) {
        snprintf(s_sd_selftest_result, sizeof(s_sd_selftest_result), "not mounted");
        return ESP_ERR_INVALID_STATE;
    }
    float wk = 0, rk = 0;
    esp_err_t err = sdcard_selftest(&wk, &rk);
    if (err == ESP_OK) {
        snprintf(s_sd_selftest_result, sizeof(s_sd_selftest_result),
                 "ok -- %.0f KB/s write, %.0f KB/s read", (double)wk, (double)rk);
    } else {
        snprintf(s_sd_selftest_result, sizeof(s_sd_selftest_result), "FAILED -- see device log");
    }
    return err;
}

/* POST /test/sd -- plain-text result the DVT harness greps for "ok"
 * (verify.py's t_sd) -- keep that substring in every outcome's text if
 * editing this. Diagnostics tab's own button still points here, unchanged. */
static esp_err_t test_sd_handler(httpd_req_t *req)
{
    esp_err_t err = run_sd_selftest();
    if (err == ESP_ERR_INVALID_STATE) { httpd_resp_sendstr(req, "sd: not mounted\n"); return ESP_OK; }
    char resp[128];
    snprintf(resp, sizeof(resp), "sd: %s\n", s_sd_selftest_result);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* POST /sd_selftest_ui -- same test as /test/sd, but for the Storage tab's
 * "Run self-test" button: redirects back so the result shows inline in
 * append_sdcard_info_card() instead of navigating to a bare text response.
 * Kept separate from /test/sd rather than branching that handler on an
 * Accept header or similar -- the DVT harness's contract there (plain text,
 * "ok" substring) is worth not touching at all. */
static esp_err_t sd_selftest_ui_handler(httpd_req_t *req)
{
    run_sd_selftest();
    return redirect_to(req, "/settings?tab=storage");
}

/* POST /sd_format -- wipes the mounted microSD card. Real, irreversible
 * data loss -- the Storage tab's own confirm() dialog is the only guard,
 * this handler itself just does it. */
/* Routes that wipe something act only on a form that carries confirm=<word>.
 * The Settings page's own buttons add it (behind a JavaScript confirm()); a
 * stray, scripted or cross-site POST doesn't, so it can't reformat a card or
 * erase the settings by accident, whether or not a web password is set.
 * (Added after a test request to /sd_format formatted a card on a board
 * whose password had just been removed.) Answers the request itself when it
 * returns false. */
static bool destructive_confirmed(httpd_req_t *req, const char *word)
{
    char body[64] = "", got[24] = "";
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    form_field(body, "confirm", got, sizeof(got));
    if (strcmp(got, word) == 0) return true;
    ESP_LOGW(TAG, "refused %s: no confirmation in the request", req->uri);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
        "This erases data, so it only runs from its button on the Settings page "
        "(or with confirm=<word> in the form).");
    return false;
}

static esp_err_t sd_format_handler(httpd_req_t *req)
{
    if (!destructive_confirmed(req, "format")) return ESP_OK;
    esp_err_t err = sdcard_format();
    if (err == ESP_OK) {
        s_sd_selftest_result[0] = '\0'; /* stale after a wipe -- re-run to get a fresh number */
        ESP_LOGI(TAG, "SD card formatted via web UI");
        activity_log("microSD card formatted");
    } else {
        ESP_LOGW(TAG, "SD format failed: %s", esp_err_to_name(err));
    }
    return redirect_to(req, "/settings?tab=storage");
}

/* POST /sd_force_format -- for a card sdcard_needs_format() flagged (talks
 * fine over SPI, no valid FAT filesystem): formats and mounts it in one
 * step, since /sd_format above requires an already-mounted card, which this
 * one by definition isn't. Real, irreversible data loss, same as
 * /sd_format -- the Storage tab's own confirm() dialog is the only guard. */
static esp_err_t sd_force_format_handler(httpd_req_t *req)
{
    if (!destructive_confirmed(req, "format")) return ESP_OK;
    esp_err_t err = sdcard_force_format();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SD card reformatted (was unmounted/wrong filesystem) via web UI");
        activity_log("microSD card reformatted as FAT32 (was unrecognized)");
    } else {
        ESP_LOGW(TAG, "SD force-format failed: %s", esp_err_to_name(err));
    }
    return redirect_to(req, "/settings?tab=storage");
}

/* ---- Speaker (earpiece) volume: live tuning + persistence ----
 * Webui counterpart to the bring-up `spkamp` console command -- same
 * ES8388 LOUT1VOL/ROUT1VOL convention (0=mute, 33=0dB, 1dB/step), same
 * per-line NVS persistence (board_speaker_volume_get/set). */
/* Sets one line's channel while preserving the other's current value --
 * es8388_set_dac_volume() always writes both at once, and this endpoint is
 * only ever asked to change one. */
static esp_err_t speaker_volume_apply(int line, uint8_t vol)
{
    uint8_t l = (line == 0) ? vol : es8388_shadow(ES8388_REG_LOUT1VOL);
    uint8_t r = (line == 1) ? vol : es8388_shadow(ES8388_REG_ROUT1VOL);
    return es8388_set_dac_volume(l, r);
}

/* GET /api/voice_fx -- live levels through each line's voice effect, for the
 * Diagnostics card. Reading resets the stats window (see voice_fx_take_stats). */
static esp_err_t voice_fx_json_handler(httpd_req_t *req)
{
    char out[900];
    int o = appendf(out, sizeof(out), 0, "[");
    int lines = board_hw_config_get().num_lines;
    for (int l = 0; l < lines && l < AUDIO_NUM_LINES; l++) {
        voice_fx_stats_t d, u;
        audio_voice_fx_stats(l, true, &d);
        audio_voice_fx_stats(l, false, &u);
        #define DB(v) ((v) > 0 ? 20.0f * log10f((float)(v) / 32768.0f) : -99.0f)
        o = appendf(out, sizeof(out), o,
            "%s{\"line\":%d,\"fx\":%d,\"name\":\"%s\","
            "\"down\":{\"n\":%lu,\"in_pk\":%.1f,\"in_rms\":%.1f,\"out_pk\":%.1f,\"out_rms\":%.1f,\"lim\":%lu},"
            "\"up\":{\"n\":%lu,\"in_pk\":%.1f,\"in_rms\":%.1f,\"out_pk\":%.1f,\"out_rms\":%.1f,\"lim\":%lu}}",
            l ? "," : "", l, (int)audio_voice_fx(l), voice_fx_name(audio_voice_fx(l)),
            (unsigned long)d.samples, DB(d.in_peak), DB((int32_t)d.in_rms), DB(d.out_peak),
            DB((int32_t)d.out_rms), (unsigned long)d.limited,
            (unsigned long)u.samples, DB(u.in_peak), DB((int32_t)u.in_rms), DB(u.out_peak),
            DB((int32_t)u.out_rms), (unsigned long)u.limited);
        #undef DB
    }
    (void)appendf(out, sizeof(out), o, "]");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

/* POST /voice_fx_test -- body line=N&fx=N. Sets a line's effect by hand for
 * diagnostics (it ends on hang-up like any effect). Used by fetch(). */
static esp_err_t voice_fx_test_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, fx_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "fx", fx_s, sizeof(fx_s));
    int line = atoi(line_s), fx = atoi(fx_s);
    if (line < 0 || line >= AUDIO_NUM_LINES || !voice_fx_valid(fx)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "line 0-1, fx 0, 1, 2, 5 or 6"); return ESP_OK;
    }
    audio_set_voice_fx(line, (voice_fx_t)fx);
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* POST /speaker_volume_live -- body line=N&vol=N. Applies immediately,
 * does NOT persist -- the slider calls this on every drag tick (see the
 * settings page's inline script) so listening while adjusting doesn't spam
 * NVS writes. Plain-text response (not a redirect): called via fetch(),
 * never a real form submit. */
static esp_err_t speaker_volume_live_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, vol_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "vol", vol_s, sizeof(vol_s));
    int line = atoi(line_s);
    int vol = atoi(vol_s);
    if (line < 0 || line > 1 || vol < 0 || vol > 63) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "line 0-1, vol 0-63"); return ESP_OK;
    }
    speaker_volume_apply(line, (uint8_t)vol);
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* POST /speaker_volume -- body line=N&vol=N. Applies AND persists -- the
 * "Save" button next to the slider, a real form submit (unlike the live
 * endpoint above), so it redirects back to the settings page like every
 * other settings form in this file. */
static esp_err_t speaker_volume_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, vol_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "vol", vol_s, sizeof(vol_s));
    int line = atoi(line_s);
    int vol = atoi(vol_s);
    if (line < 0 || line > 1 || vol < 0 || vol > 63) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "line 0-1, vol 0-63"); return ESP_OK;
    }
    speaker_volume_apply(line, (uint8_t)vol);
    board_speaker_volume_set(line, (uint8_t)vol);

    redirect_to_referer_or(req, "/settings?tab=phone");
    return ESP_OK;
}

/* ---- AEC calibration wizard ----
 * Webui counterpart to the bring-up `echoprobe` console command, for a
 * public build where users won't have serial access. Not board-type gated
 * -- audio_echo_probe() and the AEC delay it feeds are generic across
 * codecs (see docs/signal-levels.md Sec.1C for why this, not a live
 * call, is what actually sizes a canceller, and why the per-board delay
 * can't be a shared firmware constant). */

#define AEC_CAL_REPEATS      3   /* same reasoning as echoprobe's repeat mode:
                                   * a single run is vulnerable to ambient
                                   * noise inflating the noise floor and
                                   * hiding a real echo */
#define AEC_CAL_SETTLE_MS  300
#define AEC_CAL_BURST_MS    10

/* POST /aec_measure -- body line=N. Runs a few probes back to back (see
 * AEC_CAL_REPEATS) and returns JSON with the averaged result. Read-only --
 * doesn't touch the persisted or live delay, so it's safe to call via
 * fetch() from the settings page without a page reload, unlike the actual
 * apply step below. */
static esp_err_t aec_measure_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    int line = atoi(line_s);
    if (line < 0 || line > 1) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "line 0-1"); return ESP_OK;
    }

    /* The probe needs the handset up and no call: on-hook there is no earpiece
     * path to measure, and in a call the far end's audio is in the mix. */
    tel_state_t tst = telephony_state(line);
    const char *why = NULL;
    if (tst == TEL_IDLE) why = "onhook";
    else if (tst == TEL_INCALL || tst == TEL_RINGING || tst == TEL_RINGBACK ||
             tst == TEL_BT_PASSTHROUGH || tst == TEL_PT_CONNECTING) why = "incall";
    if (why) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, why[0] == 'o' ? "{\"ok\":false,\"hits\":0,\"attempts\":0,\"reason\":\"onhook\"}"
                                              : "{\"ok\":false,\"hits\":0,\"attempts\":0,\"reason\":\"incall\"}");
        return ESP_OK;
    }

    int hits = 0, unsteady = 0, failed = 0;
    double delay_sum = 0, tail_sum = 0, peak_sum = 0;
    for (int i = 0; i < AEC_CAL_REPEATS; i++) {
        audio_echo_probe_t res;
        if (!audio_echo_probe(line, 1000, AEC_CAL_BURST_MS, 400, NULL, 0, &res)) { failed++; continue; }
        if (!res.noise_steady) unsteady++;
        if (res.noise_steady && res.leak_detected) {
            hits++;
            delay_sum += res.delay_ms;
            tail_sum += res.tail_ms;
            peak_sum += res.peak;
        }
        if (i + 1 < AEC_CAL_REPEATS) vTaskDelay(pdMS_TO_TICKS(AEC_CAL_SETTLE_MS));
    }

    telephony_resume_dialtone(line);   /* the measurement silenced the dial tone */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "attempts", AEC_CAL_REPEATS);
    if (failed == AEC_CAL_REPEATS) cJSON_AddStringToObject(root, "reason", "failed");
    else if (hits == 0 && unsteady > 0) cJSON_AddStringToObject(root, "reason", "noisy");
    cJSON_AddNumberToObject(root, "hits", hits);
    if (hits > 0) {
        double delay_ms = delay_sum / hits, tail_ms = tail_sum / hits;
        double span_ms = delay_ms + tail_ms;
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "delay_ms", delay_ms);
        cJSON_AddNumberToObject(root, "tail_ms", tail_ms);
        cJSON_AddNumberToObject(root, "span_ms", span_ms);
        cJSON_AddNumberToObject(root, "taps", span_ms * 8.0);
        /* delay_ms is where the echo PEAKS. The canceller's delay is where its
         * window STARTS, so it has to sit before the echo begins: back by the
         * burst's own length (the peak can fall anywhere in it) plus margin
         * for the probe's start-of-capture slack. The window is 40 ms long,
         * so starting early costs nothing. */
        int anchor = (int)(delay_ms + 0.5) - AEC_CAL_BURST_MS - 5;
        if (anchor < 0) anchor = 0;
        cJSON_AddNumberToObject(root, "anchor_ms", anchor);
        /* How far below the played burst (0.8 of full scale) the echo came back. */
        double peak = peak_sum / hits;
        cJSON_AddNumberToObject(root, "loss_db", peak > 0 ? 20.0 * log10(0.8 * 32767.0 / peak) : 99.0);
    } else {
        cJSON_AddBoolToObject(root, "ok", false);
    }
    char *text = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "{}");
    cJSON_Delete(root);
    free(text);
    return ESP_OK;
}

/* POST /aec_delay_apply -- body line=N&ms=N. The wizard's "Apply this
 * value" step: persists (survives reboot) and applies live (aec_set_delay_ms
 * resets the adaptive filter, same as the console `aec delay` command) so
 * it takes effect on the next call without one. A real form submit, so it
 * redirects like every other settings form here. */
static esp_err_t aec_delay_apply_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, ms_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "ms", ms_s, sizeof(ms_s));
    int line = atoi(line_s);
    long ms = strtol(ms_s, NULL, 10);
    if (line < 0 || line > 1 || ms < 0 || ms > AEC_MAX_DELAY_MS) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad line/ms"); return ESP_OK;
    }
    if (aec_set_delay_ms(line, (uint32_t)ms) == ESP_OK) {
        board_aec_delay_set(line, (uint32_t)ms);
    }

    redirect_to_referer_or(req, "/settings?tab=diag");   /* stay on whichever tab the form was on */
    return ESP_OK;
}

/* POST /aec_enable -- body line=N&on=0|1. Saved: the line comes back on
 * after a restart, but only under the same canceller (AEC_SAVE_VERSION). */
static esp_err_t aec_enable_handler(httpd_req_t *req)
{
    char body[64], line_s[8] = {0}, on_s[8] = {0};
    if (!read_form_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body"); return ESP_OK;
    }
    form_field(body, "line", line_s, sizeof(line_s));
    form_field(body, "on", on_s, sizeof(on_s));
    int line = atoi(line_s);
    if (line < 0 || line > 1) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad line"); return ESP_OK;
    }
    bool on = on_s[0] == '1';
    aec_set_enabled(line, on);
    board_aec_on_set(line, on ? AEC_SAVE_VERSION : 0);

    redirect_to_referer_or(req, "/settings?tab=diag");
    return ESP_OK;
}

/* GET /voip_server_script -- downloadable bash script that provisions this
 * phone's line(s) as SIP peers on an Asterisk/PBX box, generated from the
 * currently-saved config (Settings -> VOIP). Marker-tagged blocks (named
 * after the board) so re-running it (config changed, or alongside other
 * phones' scripts on the same server) replaces just this phone's own
 * blocks -- sed-deletes the old marked block before appending the new one,
 * rather than overwriting the whole file the way a from-scratch installer
 * would. */
static esp_err_t voip_server_script_handler(httpd_req_t *req)
{
    if (!require_signed_in(req)) return ESP_OK;
    /* The hostname form of the board name ([a-z0-9-] only), never the
     * free-form name: this script is run with sudo on the PBX, and the name
     * is settable by anyone on the LAN. */
    char name[32];
    board_hostname(name, sizeof(name));

    char *buf = malloc(4096);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    int off = 0;
    off = appendf(buf, 4096, off,
        "#!/bin/bash\n"
        "# Asterisk setup for rotary phone gateway '%s' -- generated from its\n"
        "# Settings -> VOIP page. Run on the Asterisk/PBX box (sudo).\n"
        "set -e\n"
        "which asterisk >/dev/null || { echo \"installing asterisk...\"; apt-get update && apt-get install -y asterisk; }\n"
        "\n"
        "PJSIP=/etc/asterisk/pjsip.conf\n"
        "EXT=/etc/asterisk/extensions.conf\n"
        "touch \"$PJSIP\" \"$EXT\"\n"
        "\n"
        "grep -q '^\\[transport-udp\\]' \"$PJSIP\" || cat >> \"$PJSIP\" <<'TRANSPORT'\n"
        "[transport-udp]\n"
        "type=transport\n"
        "protocol=udp\n"
        "bind=0.0.0.0:5060\n"
        "TRANSPORT\n"
        "\n"
        "grep -q '^\\[rotary\\]' \"$EXT\" || cat >> \"$EXT\" <<'CONTEXT'\n"
        "[rotary]\n"
        "CONTEXT\n",
        name);

    int num_lines = board_hw_config_get().num_lines;
    for (int line = 0; line < num_lines; line++) {
        const char *user = voip_user(line);
        const char *pass = voip_pass(line);
        if (!user[0]) continue; /* line not configured yet -- nothing to provision */
        /* Both land in a script run as root on the PBX: only a dialable
         * number, and no control characters (a newline in the password
         * could end the heredoc early and run the rest as commands). */
        bool pass_ok = true;
        for (const char *c = pass; *c; c++) if ((unsigned char)*c < 0x20) pass_ok = false;
        if (!all_digits(user) || !pass_ok) {
            off = appendf(buf, 4096, off,
                "\n# line %d skipped: its number must be digits only and its password "
                "can't contain control characters -- fix it in Settings -> VOIP\n", line + 1);
            continue;
        }
        off = appendf(buf, 4096, off,
            "\n"
            "# ---- %s line %d (%s) ----\n"
            "sed -i \"/^; BEGIN %s-line%d/,/^; END %s-line%d/d\" \"$PJSIP\"\n"
            "cat >> \"$PJSIP\" <<'PEER'\n"  /* quoted: bash expands nothing inside */
            "; BEGIN %s-line%d\n"
            "[%s]\n"
            "type=aor\n"
            "max_contacts=1\n"
            "remove_existing=yes\n"
            "\n"
            "[%s]\n"
            "type=auth\n"
            "auth_type=userpass\n"
            "username=%s\n"
            "password=%s\n"
            "\n"
            "[%s]\n"
            "type=endpoint\n"
            "context=rotary\n"
            "disallow=all\n"
            "allow=ulaw,alaw,opus\n"
            "auth=%s\n"
            "aors=%s\n"
            "transport=transport-udp\n"
            "identify_by=username\n"
            /* This board advertises its own LAN IP in SDP/Contact (no
             * STUN/ICE -- see voip.c's own "no TLS/SRTP" doc comment) --
             * fine on the same LAN as the server, but if this board is at a
             * remote site, that private address is useless to the server
             * for return traffic. These two tell Asterisk to ignore what
             * the board *claims* its address is and instead learn the real
             * one from where REGISTER/RTP packets actually arrive from
             * (standard practice for any client behind NAT that can't
             * self-report a public address -- most consumer routers don't
             * allow that without STUN). Harmless on a LAN-only setup too,
             * so always on rather than conditional. */
            "rewrite_contact=yes\n"
            "rtp_symmetric=yes\n"
            /* Purely a display label for the server admin's own benefit --
             * shows up in "pjsip show endpoints"/"show contacts" so several
             * boards' extensions don't all look like bare interchangeable
             * numbers. Doesn't touch the extension itself: that stays plain
             * digits (dialable from a rotary/DTMF phone), unlike a scheme
             * that puts the board name IN the extension/username (e.g.
             * "dualphone2-1234") -- letters and hyphens aren't dialable at
             * all from a physical phone, so that string could never be
             * something another line actually dials to reach this one. */
            "callerid=\"%s Line %d\" <%s>\n"
            "; END %s-line%d\n"
            "PEER\n"
            /* Same marker-delete-then-reinsert approach as the pjsip.conf
             * block above, not a bare "grep -v the exten line" -- this
             * dialplan entry is 2 lines (exten => + a continuation same =>),
             * and grep -v only ever dropped the first, leaving an orphaned
             * " same => n,Hangup()" behind on every re-run that silently
             * glued itself onto whatever extension happened to follow it in
             * the file. Wrapping the whole block in its own BEGIN/END
             * markers makes the delete exact regardless of line count. */
            "sed -i \"/^; BEGIN %s-line%d-ext/,/^; END %s-line%d-ext/d\" \"$EXT\"\n"
            "awk -v u=\"%s\" '{print} /^\\[rotary\\]$/{print \"; BEGIN %s-line%d-ext\"; "
            "print \"exten => \" u \",1,Dial(PJSIP/\" u \",30)\"; print \" same => n,Hangup()\"; "
            "print \"; END %s-line%d-ext\"}' \"$EXT\" > \"$EXT.tmp\" && mv \"$EXT.tmp\" \"$EXT\"\n",
            name, line, user,           /* comment */
            name, line, name, line,     /* sed delete marker range */
            name, line,                 /* BEGIN marker */
            user,                       /* [user] aor */
            user,                       /* [user] auth */
            user, pass,                 /* username=/password= */
            user,                       /* [user] endpoint */
            user, user,                 /* auth=/aors= */
            name, line, user,           /* callerid="name Line N" <user> */
            name, line,                 /* END marker */
            name, line, name, line,     /* extensions.conf sed delete marker range */
            user,                       /* awk -v u= */
            name, line,                 /* extensions.conf BEGIN marker */
            name, line);                /* extensions.conf END marker */
    }

    off = appendf(buf, 4096, off,
        "\n"
        "asterisk -rx \"pjsip reload\" 2>/dev/null || true\n"
        "asterisk -rx \"dialplan reload\" 2>/dev/null || true\n"
        "echo \"Done -- check with: asterisk -rx 'pjsip show contacts'\"\n");

    httpd_resp_set_hdr(req, "Content-Disposition",
        "attachment; filename=\"rotary-voip-server-setup.sh\"");
    httpd_resp_set_type(req, "text/x-shellscript");
    httpd_resp_send(req, buf, clamp_send_len(off, 4096));
    free(buf);
    return ESP_OK;
}

/* Builds the numbered VOIP setup steps, filled in with THIS board's current
 * config (its own address, and the currently-saved SIP server) rather than
 * generic boilerplate -- one shared builder used both by the on-page steps
 * in append_voip_tab() and the downloadable GET /voip_instructions.txt, so
 * the two can never drift out of sync with each other. */
static void build_voip_instructions(char steps[VOIP_INSTR_STEPS][VOIP_INSTR_STEP_LEN])
{
    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    const char *addr = wifi_is_connected() ? ip : "<this phone's IP>";
    /* The server setting may carry a SIP port ("host:5160"), which scp and ssh would misread. */
    char server[80];
    snprintf(server, sizeof(server), "%s", voip_server()[0] ? voip_server() : "your-asterisk-server");
    char *colon = strrchr(server, ':');
    if (colon) *colon = '\0';

    snprintf(steps[0], VOIP_INSTR_STEP_LEN,
        "Download the setup script from http://%s/voip_server_script", addr);
    snprintf(steps[1], VOIP_INSTR_STEP_LEN,
        "Copy it to your Asterisk server: scp voip_setup.sh user@%s:", server);
    snprintf(steps[2], VOIP_INSTR_STEP_LEN,
        "Run it there: ssh user@%s bash voip_setup.sh", server);
    if (voip_user(0)[0]) {
        snprintf(steps[3], VOIP_INSTR_STEP_LEN,
            "Come back to this page and check that line 1 (extension %s) shows "
            "\"registered\".", voip_user(0));
    } else {
        snprintf(steps[3], VOIP_INSTR_STEP_LEN,
            "Come back to this page and check the registration status below.");
    }
}

/* GET /voip_instructions.txt -- plain-text numbered setup steps, for anyone
 * who'd rather read/save/print them than follow the on-page copy in
 * append_voip_tab() -- same wording either way, see build_voip_instructions(). */
static esp_err_t voip_instructions_txt_handler(httpd_req_t *req)
{
    if (!require_signed_in(req)) return ESP_OK;
    char steps[VOIP_INSTR_STEPS][VOIP_INSTR_STEP_LEN];
    build_voip_instructions(steps);

    char body[VOIP_INSTR_STEPS * VOIP_INSTR_STEP_LEN + 64];
    int off = 0;
    for (int i = 0; i < VOIP_INSTR_STEPS; i++) {
        off = appendf(body, sizeof(body), off,
                         "%d. %s\n", i + 1, steps[i]);
    }
    httpd_resp_set_hdr(req, "Content-Disposition",
        "attachment; filename=\"voip_setup_instructions.txt\"");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, body, clamp_send_len(off, sizeof(body)));
    return ESP_OK;
}

/* POST /dialcode_set_code -- form body old_code=..&new_code=.. */
static esp_err_t dialcode_set_code_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char old_code[24] = {0}, new_code[24] = {0};
    form_field(body, "old_code", old_code, sizeof(old_code));
    form_field(body, "new_code", new_code, sizeof(new_code));
    dialplan_code_normalize(old_code);
    dialplan_code_normalize(new_code);

    esp_err_t err = dialplan_clip_set_code(old_code, new_code);
    if (err != ESP_OK) {
        const char *why =
            (err == ESP_ERR_INVALID_ARG)   ? "code must be 2-10 digits, * or #" :
            (err == ESP_ERR_INVALID_STATE) ? code_clash_text() :
            (err == ESP_ERR_NOT_FOUND)     ? "code not found" : esp_err_to_name(err);
        ESP_LOGW(TAG, "dialcode_set_code '%s' -> '%s' failed: %s", old_code, new_code, why);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /dialcode_set_desc -- form body code=..&desc=.. (relabels an
 * existing code, builtin or not -- see dialplan_clip_set_desc()). */
static esp_err_t dialcode_set_desc_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char code[24] = {0}, desc[64] = {0};
    form_field(body, "code", code, sizeof(code));
    dialplan_code_normalize(code);
    form_field(body, "desc", desc, sizeof(desc));

    esp_err_t err = dialplan_clip_set_desc(code, desc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "dialcode_set_desc '%s' -> '%s' failed: %s", code, desc, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        return ESP_OK;
    }

    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /dialcode_set_file -- code=..&file=name.wav : which file a code plays.
 * Lets a built-in code move to a newer clip without removing the code. */
/* A dial code's file name: letters, digits, _ - . ending in .wav or .mp3. */
static bool clip_name_ok(const char *file)
{
    size_t n = strlen(file);
    if (n <= 4 || (strcasecmp(file + n - 4, ".wav") && strcasecmp(file + n - 4, ".mp3"))) return false;
    for (const char *c = file; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-' && *c != '.') return false;
    return true;
}

static esp_err_t dialcode_set_file_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char code[24] = {0}, file[STORAGE_MAX_NAME] = {0};
    form_field(body, "code", code, sizeof(code));
    dialplan_code_normalize(code);
    form_field(body, "file", file, sizeof(file));
    if (!clip_name_ok(file)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "The file name must be letters, digits, _ - . and end in .wav or .mp3");
        return ESP_OK;
    }
    esp_err_t err = dialplan_clip_set_filename(code, file);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        return ESP_OK;
    }
    activity_log("Dial code %s now plays %s", code, file);
    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /dialcode_add -- new_code=&desc=&file=<a file already uploaded to /media>. Without
 * file it only answers whether the code could be added (the page asks before uploading). */
static esp_err_t dialcode_add_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char code[24] = {0}, desc[64] = {0}, file[STORAGE_MAX_NAME] = {0};
    form_field(body, "new_code", code, sizeof(code));
    form_field(body, "desc", desc, sizeof(desc));
    form_field(body, "file", file, sizeof(file));
    dialplan_code_normalize(code);
    if (file[0] && !clip_name_ok(file)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad file name");
        return ESP_OK;
    }
    esp_err_t err = dialplan_clip_check_new(code);
    if (err == ESP_OK && file[0]) err = dialplan_clip_add(code, file, desc[0] ? desc : file);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            err == ESP_ERR_INVALID_ARG ? "code must be 2-10 digits, * or #" :
                            err == ESP_ERR_INVALID_STATE ? code_clash_text() : "dial code limit reached");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* POST /fixed_code_set -- def=<default code>&new_code=<code, or empty to reset> */
static esp_err_t fixed_code_set_handler(httpd_req_t *req)
{
    char body[WIFI_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char def[16] = {0}, new_code[24] = {0};
    form_field(body, "def", def, sizeof(def));
    form_field(body, "new_code", new_code, sizeof(new_code));
    dialplan_code_normalize(new_code);
    esp_err_t err = dialplan_fixed_set_code(def, new_code);
    if (err != ESP_OK) {
        const char *why =
            (err == ESP_ERR_INVALID_ARG)   ? "code must be 2-10 digits, * or #" :
            (err == ESP_ERR_INVALID_STATE) ? code_clash_text() :
            (err == ESP_ERR_NOT_FOUND)     ? "no such built-in code" : esp_err_to_name(err);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_OK;
    }
    activity_log("Built-in code %s now answers to %s", def, new_code[0] ? new_code : def);
    return redirect_to(req, "/settings?tab=dialcodes#builtin");
}

/* POST /dialcode_delete/<code> */
/* POST /pin_action_set -- code=..&gpio=..&secs=..&desc=.. */
static esp_err_t pin_action_set_handler(httpd_req_t *req)
{
    char body[256];
    READ_FORM_OR_RETURN(req, body);
    char code[24] = "", gpio_s[8] = "", secs_s[8] = "", desc[40] = "";
    form_field(body, "code", code, sizeof(code));
    dialplan_code_normalize(code);
    form_field(body, "gpio", gpio_s, sizeof(gpio_s));
    form_field(body, "secs", secs_s, sizeof(secs_s));
    form_field(body, "desc", desc, sizeof(desc));
    int gpio = atoi(gpio_s), secs = atoi(secs_s);
    if (!auxpins_valid(gpio)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "that isn't one of the four spare pins");
        return ESP_OK;
    }
    esp_err_t err = dialplan_pin_set(code, gpio, secs, desc);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, code_clash_text());
        return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            err == ESP_ERR_NO_MEM ? "All slots are used (pin outputs and Home Assistant codes share them)."
                                   : "The code must be 2 to 6 digits, and seconds 0 to 3600.");
        return ESP_OK;
    }
    char pl[16];
    activity_log("Pin dial code %s set: %s, %s", code, auxpins_label(gpio, pl, sizeof(pl)),
                 secs ? "timed" : "toggle");
    return redirect_to(req, "/settings?tab=dialcodes#pins");
}

/* POST /callcap_arm and /callcap_cancel -- see callcap.h. */
static esp_err_t callcap_arm_handler(httpd_req_t *req)
{
    /* where=flash records to internal flash even with a card in (for testing
     * that path); the card's own button doesn't send it. */
    char body[64] = "", where[8] = "";
    int len = recv_all(req, body, sizeof(body) - 1);
    if (len > 0) { body[len] = '\0'; form_field(body, "where", where, sizeof(where)); }
    esp_err_t err = callcap_arm(strcmp(where, "flash") == 0);
    if (err == ESP_ERR_NO_MEM) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "Internal flash has less than 20 seconds of room: delete some files under Settings -> "
            "Storage, or fit a microSD card.");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "A call recording is already armed or running.");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=diag");
}

static esp_err_t callcap_cancel_handler(httpd_req_t *req)
{
    callcap_cancel();
    return redirect_to(req, "/settings?tab=diag");
}

/* POST /livestream, action=on|off|newkey -- see livestream.h. */
static esp_err_t livestream_handler(httpd_req_t *req)
{
    char body[64] = "", action[8] = "";
    int len = recv_all(req, body, sizeof(body) - 1);
    if (len > 0) { body[len] = '\0'; form_field(body, "action", action, sizeof(action)); }
    esp_err_t err = ESP_OK;
    if (strcmp(action, "newkey") == 0) {
        livestream_new_key();
    } else if (strcmp(action, "off") == 0) {
        livestream_set_enabled(false);
    } else if (strcmp(action, "on") == 0) {
        err = livestream_set_enabled(true);
    } else if (strcmp(action, "on0") == 0 || strcmp(action, "on1") == 0) {
        /* Refused while it's on (a stale page): the line only changes with a turn-off in between. */
        if (livestream_set_line(action[2] - '0') == ESP_OK) err = livestream_set_enabled(true);
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough free memory to start the live audio right now (it needs about 26 KB spare). Try again in a minute.");
        return ESP_OK;
    }
    return redirect_to(req, "/settings?tab=diag#livestream");
}

/* POST /messages_seen -- clears the new-message count (Home Assistant's
 * "Mark messages heard"; opening the Recordings page does the same). */
static esp_err_t messages_seen_handler(httpd_req_t *req)
{
    telephony_messages_seen();
    return redirect_to(req, "/recordings");
}

/* POST /ha_code_set -- code=..&desc=.. : a Home Assistant code (a pin code
 * with no pin). */
static esp_err_t ha_code_set_handler(httpd_req_t *req)
{
    char body[256];
    READ_FORM_OR_RETURN(req, body);
    char code[24] = "", desc[40] = "";
    form_field(body, "code", code, sizeof(code));
    dialplan_code_normalize(code);
    form_field(body, "desc", desc, sizeof(desc));
    esp_err_t err = dialplan_pin_set(code, DIALPLAN_PIN_NONE, 0, desc);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            err == ESP_ERR_INVALID_STATE ? code_clash_text()
          : err == ESP_ERR_NO_MEM        ? "All slots are used (pin outputs and Home Assistant codes share them)."
                                         : "The code must be 2 to 6 digits.");
        return ESP_OK;
    }
    activity_log("Home Assistant code %s set", code);
    return redirect_to(req, "/settings?tab=dialcodes#hacodes");
}

/* POST /pin_action_delete/<code> and /pin_action_test/<code> */
static esp_err_t pin_action_delete_handler(httpd_req_t *req)
{
    const char *prefix = "/pin_action_delete/";
    if (strncmp(req->uri, prefix, strlen(prefix)) != 0) { httpd_resp_send_404(req); return ESP_OK; }
    dialplan_pin_remove(req->uri + strlen(prefix));
    return redirect_to(req, "/settings?tab=dialcodes#pins");
}

static esp_err_t pin_action_test_handler(httpd_req_t *req)
{
    const char *prefix = "/pin_action_test/";
    if (strncmp(req->uri, prefix, strlen(prefix)) != 0) { httpd_resp_send_404(req); return ESP_OK; }
    const char *code = req->uri + strlen(prefix);
    dialplan_pin_entry_t pins[DIALPLAN_MAX_PIN_ACTIONS];
    size_t n = dialplan_list_pin_entries(pins, DIALPLAN_MAX_PIN_ACTIONS);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(pins[i].code, code) == 0) {
            if (pins[i].gpio == DIALPLAN_PIN_NONE) {
                webhook_event("dial", 0, code);
                activity_log("Home Assistant code %s tested", code);
                return redirect_to(req, "/settings?tab=dialcodes#hacodes");
            }
            esp_err_t err = auxpins_pulse(pins[i].gpio, pins[i].secs);
            char pl[16];
            if (err == ESP_OK) activity_log("Pin dial code %s tested: %s", code,
                                            auxpins_label(pins[i].gpio, pl, sizeof(pl)));
            break;
        }
    }
    return redirect_to(req, "/settings?tab=dialcodes#pins");
}

static esp_err_t dialcode_delete_handler(httpd_req_t *req)
{
    const char *prefix = "/dialcode_delete/";
    if (strncmp(req->uri, prefix, strlen(prefix)) != 0) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    char code[24];
    if (!media_name_from_uri(req->uri, prefix, code, sizeof(code))) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    esp_err_t err = dialplan_clip_remove(code);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "dialcode_delete '%s' failed: %s", code, esp_err_to_name(err));
    }

    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /media_delete/<name> -- plain HTML-form-friendly delete (browsers
 * can't send DELETE from a <form>), redirects back to whichever page the
 * delete was clicked from so it just refreshes with the file gone -- this
 * form is now shared by both the Recordings page and Settings -> Storage
 * (see append_storage_table()), so it can no longer just always assume
 * Settings the way it did when Storage was the form's only caller. */
static esp_err_t media_delete_handler(httpd_req_t *req)
{
    char name[STORAGE_MAX_NAME];
    if (!media_name_from_uri(req->uri, "/media_delete/", name, sizeof(name))) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }

    esp_err_t err = storage_delete(name);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "delete '%s' failed: %s", name, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "deleted '%s' via web UI", name);
    }

    /* return_to is attacker-influenceable POST body content (anyone on the
     * LAN could POST here directly with any value), so it's allowlisted
     * against known exact values rather than dropped straight into the
     * Location header -- an unvalidated redirect target would be an open
     * redirect. Falls back to Settings -> Storage if missing/unrecognized
     * (e.g. a request with no body at all). */
    char body[64] = {0};
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int r = recv_all(req, body, req->content_len);
        if (r > 0) body[r] = '\0';
    }
    char return_to[32] = "";
    form_field(body, "return_to", return_to, sizeof(return_to));

    const char *loc = "/settings?tab=storage";
    if (strcmp(return_to, "/recordings") == 0) loc = "/recordings";
    else if (strcmp(return_to, "/settings?tab=phone") == 0) loc = "/settings?tab=phone";

    return redirect_to(req, loc);
}

/* POST /media_delete_bulk -- the "select multiple, delete selected" form
 * from append_storage_table()'s checkboxes: body is a normal urlencoded
 * POST with one repeated "names=<file>" field per checked box plus
 * "return_to" (same allowlisted-redirect handling as media_delete_handler()
 * just above). Heap-allocated receive buffer sized to the real body
 * (capped) instead of a stack buffer -- with up to STORAGE_LIST_MAX (100)
 * rows each contributing "names=<32 chars>&", a full "select all" on a
 * large listing is a few KB, too much to put on the httpd worker's stack
 * (see STORAGE_LIST_MAX's own doc comment on a prior real stack overflow
 * here). Deletes whatever names parse out and don't care about ordering or
 * duplicates; a name that fails to delete (already gone, bad name) is
 * logged and skipped rather than aborting the rest of the batch. */
#define MEDIA_DELETE_BULK_MAX_BODY 8192

static esp_err_t media_delete_bulk_handler(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        return redirect_to(req, "/settings?tab=storage");
    }
    size_t body_cap = (size_t)req->content_len;
    if (body_cap > MEDIA_DELETE_BULK_MAX_BODY) body_cap = MEDIA_DELETE_BULK_MAX_BODY;
    char *body = malloc(body_cap + 1);
    if (!body) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t total = 0;
    while (total < body_cap) {
        int r = httpd_req_recv(req, body + total, body_cap - total);
        if (r <= 0) break;
        total += (size_t)r;
        g_webui_progress++;
    }
    body[total] = '\0';

    int deleted = 0, failed = 0;
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        if (plen > 6 && strncmp(p, "names=", 6) == 0) {
            /* Decode first, then length-check: %XX escapes make the encoded
             * form up to 3x longer than the name itself. */
            char name[STORAGE_MAX_NAME * 3];
            size_t vlen = plen - 6;
            if (vlen >= sizeof(name)) vlen = sizeof(name) - 1;
            memcpy(name, p + 6, vlen);
            name[vlen] = '\0';
            url_decode(name);
            if (name[0] && strlen(name) < STORAGE_MAX_NAME) {
                if (storage_delete(name) == ESP_OK) {
                    deleted++;
                    ESP_LOGI(TAG, "deleted '%s' via web UI (bulk)", name);
                } else {
                    failed++;
                    ESP_LOGW(TAG, "bulk delete '%s' failed", name);
                }
            }
        }
        p = amp ? amp + 1 : NULL;
    }
    ESP_LOGI(TAG, "bulk delete: %d removed, %d failed", deleted, failed);

    char return_to[32] = "";
    form_field(body, "return_to", return_to, sizeof(return_to));
    free(body);

    const char *loc = "/settings?tab=storage";
    if (strcmp(return_to, "/recordings") == 0) loc = "/recordings";
    else if (strcmp(return_to, "/settings?tab=phone") == 0) loc = "/settings?tab=phone";

    return redirect_to(req, loc);
}


/* "401" -> "4-0-1", matching how the Pi guide and DIAL_CODES.md write codes. */
static void hyphenate_code(const char *code, char *out, size_t outsz)
{
    size_t o = 0;
    for (size_t i = 0; code[i] != '\0' && o + 2 < outsz; i++) {
        if (i) out[o++] = '-';
        out[o++] = code[i];
    }
    out[o] = '\0';
}

/* pill: 0 = none, 1 = "enabled", 2 = "disabled" -- only for the codes that belong to an optional feature
 * with its own on/off switch (Bluetooth, VoIP, Home Assistant). */
static int append_guide_row(char *buf, size_t cap, int off, const char *code,
                             const char *desc, int pill)
{
    char hy[24];
    hyphenate_code(code, hy, sizeof(hy));
    char edesc[96 * 6]; /* descriptions are user-editable (Settings -> Dial Codes) */
    html_escape(desc ? desc : "", edesc, sizeof(edesc));
    return appendf(buf, cap, off,
        "<div class=\"code-row\"><span class=\"code\">%s</span>"
        "%s%s%s"
        "<span class=\"desc\">%s</span></div>",
        hy,
        pill ? (pill == 1 ? "<span class=\"pill on\">" : "<span class=\"pill off\">") : "",
        pill ? (pill == 1 ? "enabled" : "disabled") : "",
        pill ? "</span>" : "", edesc);
}

/* Card-rendering for the dial-code guide -- formerly its own /guide page
 * (guide_handler), now rendered inline on the Status page (index_handler)
 * below the status/line cards and the activity panel; /guide itself just
 * redirects to / for old bookmarks (see redirect_to_index_handler()).
 * Caller opens the "<div class=\"cards\">" wrapper (shared with the
 * status/line cards above it on that page) and appends the closing
 * "</main></body></html>" after this returns -- this only fills in the
 * cards themselves plus the closing hint paragraph, same content
 * guide_handler used to generate from this same live table
 * (dialplan_list()/dialplan_list_clip_entries()) -- that invariant (the
 * guide can't drift out of sync with what dialplan_feed() actually
 * matches) is unchanged, only WHERE it's rendered moved. */
/* 4xx-ish: clip codes (Settings -> Dial Codes) -- builtins plus anything a
 * user added. No fixed prefix any more, since codes are freely reassignable
 * (see dialplan_clip_entry_t), so this is placed by convention where 4xx
 * used to live. One-shot: calling it twice emits nothing the second time. */
static bool s_guide_clips_done;
static int append_guide_clips(char *buf, size_t cap, int off)
{
    if (s_guide_clips_done || (size_t)off >= cap) return off;
    s_guide_clips_done = true;
    dialplan_clip_entry_t clips[DIALPLAN_MAX_CLIP_ENTRIES];
    size_t nclips = dialplan_list_clip_entries(clips, DIALPLAN_MAX_CLIP_ENTRIES);
    if (nclips == 0) return off;
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Clips &amp; functions</h2>");
    for (size_t i = 0; i < nclips && (size_t)off < cap; i++)
        off = append_guide_row(buf, cap, off, clips[i].code, clips[i].desc, 0);
    return appendf(buf, cap, off, "</div>");
}

/* Pin dial codes, as a card next to the clips. One-shot like the others. */
static bool s_guide_pins_done;
static int append_guide_pins(char *buf, size_t cap, int off)
{
    if (s_guide_pins_done || (size_t)off >= cap) return off;
    s_guide_pins_done = true;
    dialplan_pin_entry_t all[DIALPLAN_MAX_PIN_ACTIONS], pins[DIALPLAN_MAX_PIN_ACTIONS];
    size_t na = dialplan_list_pin_entries(all, DIALPLAN_MAX_PIN_ACTIONS), n = 0;
    bool active = dialplan_pins_active();
    for (size_t i = 0; i < na; i++)
        if (all[i].gpio == DIALPLAN_PIN_NONE || active) pins[n++] = all[i];
    if (n == 0) return off;
    off = appendf(buf, cap, off, "<div class=\"card\"><h2>Pin outputs &amp; Home Assistant</h2>");
    for (size_t i = 0; i < n; i++) {
        char d[96], desc_esc[96 * 6];
        if (pins[i].gpio == DIALPLAN_PIN_NONE)
            snprintf(d, sizeof(d), "Home Assistant%s", pins[i].desc[0] ? " - " : "");
        else
        {
            char pl[16];
            snprintf(d, sizeof(d), "%s, %s%s%s", auxpins_label(pins[i].gpio, pl, sizeof(pl)),
                     pins[i].secs ? "high for " : "toggle",
                     pins[i].secs ? "a few s" : "", pins[i].desc[0] ? " - " : "");
        }
        size_t dl = strlen(d);
        snprintf(d + dl, sizeof(d) - dl, "%s", pins[i].desc);
        html_escape(d, desc_esc, sizeof(desc_esc));
        off = appendf(buf, cap, off,
            "<div class=\"code-row\"><span class=\"code\">%s</span>"
            "%s<span class=\"desc\">%s</span></div>",
            pins[i].code,
            pins[i].gpio == DIALPLAN_PIN_NONE
                ? (ha_feature_on() ? "<span class=\"pill on\">enabled</span>" : "<span class=\"pill off\">disabled</span>")
                : "",
            desc_esc);
    }
    return appendf(buf, cap, off, "</div>");
}

static bool s_guide_voip_done;
static int append_guide_voip(char *buf, size_t cap, int off)
{
    if (s_guide_voip_done || (size_t)off >= cap) return off;
    s_guide_voip_done = true;
    return appendf(buf, cap, off,
        "<div class=\"card\"><h2>VoIP</h2>"
        "<div class=\"code-row\"><span class=\"code\">5-5-5-x-x-x-x</span>"
        "%s<span class=\"desc\">7-digit extension</span></div></div>",
        voip_is_enabled() ? "<span class=\"pill on\">enabled</span>" : "<span class=\"pill off\">disabled</span>");
}

static int append_dialguide_cards(char *buf, size_t cap, int off,
                                   dialplan_entry_info_t *entries, size_t n)
{
    s_guide_clips_done = false;
    s_guide_voip_done = false;
    s_guide_pins_done = false;

    /* Cards are grouped by what a code does, not by its number: the numbers
     * can be changed, and clips, switches and added codes have no fixed
     * prefix. Calls, then operator and messages, then clips, then switches
     * and Home Assistant, then settings. */

    /* Calls: the other line (321-324), the SIP server (its prefix, then the
     * number) and, with a Bluetooth module, calling out through the paired
     * phone. 9 and the SIP prefix are matched directly in dialplan_feed(), so
     * they are synthetic rows. */
    bool bt_row = board_hw_config_get().has_bt_module;
    size_t in_calls = 0;
    for (size_t i = 0; i < n; i++) if (entries[i].group == DIALPLAN_GROUP_CALLS) in_calls++;
    if (off > 0 && (size_t)off < cap) {
        off = appendf(buf, cap, off, "<div class=\"card\"><h2>Calls</h2>");
        for (size_t i = 0; i < n && (size_t)off < cap; i++) {
            if (entries[i].group != DIALPLAN_GROUP_CALLS) continue;
            off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
        }
        {
            /* "5-5-5-x-x-x-x", or "5-5-5-number" for any length. */
            char shape[64] = "";
            size_t o = 0;
            for (const char *q = dialplan_sip_prefix(); *q && o + 3 < sizeof(shape); q++)
                o += (size_t)snprintf(shape + o, sizeof(shape) - o, "%s%c", o ? "-" : "", *q);
            int nd = dialplan_sip_digits();
            if (!nd) snprintf(shape + o, sizeof(shape) - o, "-number");
            for (int i = 0; i < nd && o + 3 < sizeof(shape); i++)
                o += (size_t)snprintf(shape + o, sizeof(shape) - o, "-x");
            off = appendf(buf, cap, off,
                "<div class=\"code-row\"><span class=\"code\">%s</span>"
                "%s<span class=\"desc\">Call a number on the SIP server%s</span></div>",
                shape,
                voip_is_enabled() ? "<span class=\"pill on\">enabled</span>" : "<span class=\"pill off\">disabled</span>",
                nd ? "" : " (# or a pause sends it)");
        }
        /* Other phones on this network (homecall.h), dialled by their numbers. */
        homecall_peer_t hp[HOMECALL_PEERS_MAX];
        size_t nhp = homecall_peers(hp, HOMECALL_PEERS_MAX);
        for (size_t i = 0; i < nhp && (size_t)off < cap; i++) {
            for (int l = 0; l < 2; l++) {
                if (!hp[i].number[l][0] || dialplan_home_number_problem(hp[i].number[l])) continue;
                char d[96];
                bool two = hp[i].number[0][0] && hp[i].number[1][0];
                snprintf(d, sizeof(d), "Call %s%s (board to board)", hp[i].name,
                         l ? ", line 2" : (two ? ", line 1" : ""));
                off = append_guide_row(buf, cap, off, hp[i].number[l], d, 0);
            }
        }
        if (homecall_number(0)[0] || homecall_number(1)[0]) {
            char mine[64];
            snprintf(mine, sizeof(mine), "%s%s%s", homecall_number(0),
                     homecall_number(0)[0] && homecall_number(1)[0] ? " / " : "", homecall_number(1));
            off = appendf(buf, cap, off,
                "<p class=\"hint\">This board's number for board-to-board calls: <code>%s</code></p>", mine);
        }
        if (bt_row) {
            off = appendf(buf, cap, off,
                "<div class=\"code-row\"><span class=\"code\">9 to dial out, then (x x x) x x x - x x x x</span>"
                "%s<span class=\"desc\">Call out via the paired phone (Bluetooth)</span></div>",
                bt_companion_active() ? "<span class=\"pill on\">enabled</span>" : "<span class=\"pill off\">disabled</span>");
        }
        off = appendf(buf, cap, off, "</div>");
    }
    (void)in_calls;
    s_guide_voip_done = true;

    /* Operator and messages: the operator prompt, leave a message, the
     * answering-machine greeting. */
    for (int pass = 0; pass < 2; pass++) {
        dialplan_group_t g = pass == 0 ? DIALPLAN_GROUP_MESSAGES : DIALPLAN_GROUP_CLIPS;
        size_t in_g = 0;
        for (size_t i = 0; i < n; i++) if (entries[i].group == g) in_g++;
        if (pass == 1) {
            /* Clips: the built-in ones that aren't in the clip table (pi), then
             * every clip code, one card. */
            dialplan_clip_entry_t clips[DIALPLAN_MAX_CLIP_ENTRIES];
            size_t nclips = dialplan_list_clip_entries(clips, DIALPLAN_MAX_CLIP_ENTRIES);
            if (in_g + nclips == 0 || off <= 0 || (size_t)off >= cap) continue;
            off = appendf(buf, cap, off, "<div class=\"card\"><h2>Clips &amp; functions</h2>");
            for (size_t i = 0; i < n && (size_t)off < cap; i++) {
                if (entries[i].group != g) continue;
                off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
            }
            for (size_t i = 0; i < nclips && (size_t)off < cap; i++)
                off = append_guide_row(buf, cap, off, clips[i].code, clips[i].desc, 0);
            off = appendf(buf, cap, off, "</div>");
            s_guide_clips_done = true;
            continue;
        }
        if (in_g == 0 || off <= 0 || (size_t)off >= cap) continue;
        off = appendf(buf, cap, off, "<div class=\"card\"><h2>Operator &amp; messages</h2>");
        for (size_t i = 0; i < n && (size_t)off < cap; i++) {
            if (entries[i].group != g) continue;
            off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
        }
        off = appendf(buf, cap, off, "</div>");
    }

    /* Pin outputs and Home Assistant codes. */
    off = append_guide_pins(buf, cap, off);

    /* Settings. */
    {
        size_t in_s = 0;
        for (size_t i = 0; i < n; i++) if (entries[i].group == DIALPLAN_GROUP_SETTINGS) in_s++;
        if (in_s && off > 0 && (size_t)off < cap) {
            off = appendf(buf, cap, off, "<div class=\"card\"><h2>Settings</h2>");
            for (size_t i = 0; i < n && (size_t)off < cap; i++) {
                if (entries[i].group != DIALPLAN_GROUP_SETTINGS) continue;
                off = append_guide_row(buf, cap, off, entries[i].code, entries[i].desc, 0);
            }
            off = appendf(buf, cap, off, "</div>");
        }
    }
    off = append_guide_clips(buf, cap, off);   /* no-ops: already drawn */
    off = append_guide_voip(buf, cap, off);

    /* Not dial-plan codes: in_call_key() in telephony.c. */
    if (off > 0 && (size_t)off < cap && board_voice_fx_enabled_get()) {
        telephony_fx_key_t keys[TEL_FX_KEYED];
        telephony_fx_keys(keys);
        off = appendf(buf, cap, off,
            "<div class=\"card\"><h2>During a call</h2>");
        for (int i = 0; i < TEL_FX_KEYED; i++) {
            char k[2] = { keys[i].key, 0 }, desc[40];
            if (keys[i].fx == VOICE_FX_NONE) snprintf(desc, sizeof(desc), "Normal voice");
            else snprintf(desc, sizeof(desc), "%c%s voice", toupper((unsigned char)voice_fx_name(keys[i].fx)[0]),
                          voice_fx_name(keys[i].fx) + 1);
            off = append_guide_row(buf, cap, off, k, desc, 0);
        }
        off = appendf(buf, cap, off,
            "<p class=\"hint\">Press or dial during a call. Both phones hear the change, "
            "whoever presses it.</p></div>");
    }

    if (off > 0 && (size_t)off < cap) {
        off = appendf(buf, cap, off,
            "</div>" /* .cards, opened by the caller (index_handler) */);
    }
    return off;
}

/* /guide and the old /dialplan route name both redirect here now that the
 * dial-code guide is merged into the Status page (append_dialguide_cards())
 * instead of living on its own page -- keeps old bookmarks/links working. */
static esp_err_t redirect_to_index_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t log_handler(httpd_req_t *req)
{
    size_t cap = 8200;
    char *buf = malloc(cap);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    logbuf_snapshot(buf, cap);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, buf);
    free(buf);
    return ESP_OK;
}

static esp_err_t recordings_json_handler(httpd_req_t *req)
{
    if (!require_signed_in(req)) return ESP_OK;
    storage_entry_t *entries = malloc(STORAGE_LIST_MAX * sizeof(storage_entry_t));
    size_t n = entries ? storage_list(entries, STORAGE_LIST_MAX) : 0;
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", entries[i].name);
        cJSON_AddNumberToObject(e, "size", (double)entries[i].size);
        cJSON_AddItemToArray(arr, e);
    }
    free(entries);
    char *text = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, text ? text : "[]");
    cJSON_Delete(arr);
    free(text);
    return ESP_OK;
}

static esp_err_t media_handler(httpd_req_t *req)
{
    /* Any stored audio: recordings, and the clips the Settings pages play.
     * With a web password set these need a sign-in (curl: -u admin:PASSWORD). */
    if (!require_signed_in(req)) return ESP_OK;
    /* req->uri includes any query string (e.g. "foo.wav?inline=1") and is
     * still %-encoded (links encode names with spaces etc.). */
    char name[STORAGE_MAX_NAME];
    if (!media_name_from_uri(req->uri, "/media/", name, sizeof(name))) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }

    /* Existence check + streaming both go through storage_read_open() --
     * used to be a separate storage_list()-based pre-check first, which
     * looks similar but silently disagrees with it: storage_list() dispatches
     * to WHICHEVER backend is primary (SD when mounted, else internal,
     * storage.c) and only that one, while prompt/clip uploads always land on
     * internal flash specifically (storage_write_begin_local(), so pulling
     * the card mid-use can't take dial tone or the operator message with it)
     * -- storage_read_open() correctly checks both backends via
     * resolve_existing_path(), but the old pre-check here didn't, so any
     * internal-flash-only file 404'd here the instant a card was mounted,
     * even though it played back fine moments earlier with no card in.
     * Confirmed live 2026-09-17: a freshly-generated record_prompt.wav
     * (internal-only, no bundled default to mask it) 404'd on a board with
     * an SD card mounted; operator.wav on the same board happened to still
     * "work" only because a bundled default of that exact name also exists
     * (firmware/assets/operator.wav) for the bundled-assets fallback to
     * find -- masking the same bug rather than avoiding it. */
    storage_reader_t r;
    if (storage_read_open(name, &r) != ESP_OK) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    size_t total = storage_read_size(&r);

    /* Stream in small chunks rather than malloc(size) + one-shot send --
     * clips can be a few hundred KB and the C6's heap doesn't reliably have
     * that much contiguous free RAM alongside WiFi/audio buffers (a single
     * malloc(338748) failed outright in testing). */

    /* HTTP Range support: browsers' <audio> elements routinely probe with
     * "Range: bytes=0-" (or similar) before they'll even attempt playback --
     * without a proper 206 response, several browsers (Safari especially)
     * refuse to play at all and surface a bare "error", even though a plain
     * GET of the same URL returns a perfectly valid file (confirmed via
     * curl). start/end are an inclusive byte range, end defaulting to EOF
     * when the client leaves it open ("bytes=1234-"). */
    size_t start = 0, end = total ? total - 1 : 0;
    bool has_range = false;
    /* httpd_resp_set_hdr() keeps the pointer, not a copy, and the headers go out with
     * the first chunk: these must live as long as the response. Inside the ifs below,
     * the compiler could give chunk[] the same stack, and Content-Range went out as
     * audio data (no browser would play it, 2026-12-25). */
    char rng[64], cr[64], disp[STORAGE_MAX_NAME + 32];
    if (total > 0 && httpd_req_get_hdr_value_str(req, "Range", rng, sizeof(rng)) == ESP_OK) {
        size_t rs, re;
        if (sscanf(rng, "bytes=%zu-%zu", &rs, &re) == 2) { start = rs; end = re; has_range = true; }
        else if (sscanf(rng, "bytes=%zu-", &rs) == 1)    { start = rs; has_range = true; }
        if (has_range && (start >= total || start > end)) {
            snprintf(cr, sizeof(cr), "bytes */%zu", total);
            httpd_resp_set_hdr(req, "Content-Range", cr);
            httpd_resp_set_status(req, "416 Range Not Satisfiable");
            httpd_resp_send(req, NULL, 0);
            storage_read_close(&r);
            return ESP_OK;
        }
        if (end > total - 1) end = total - 1;
    }

    /* Same URL serves both the "download" links and the <audio> players --
     * an inline request (from the player, e.g. /media/foo.wav?inline=1)
     * skips Content-Disposition: attachment so browsers play it in place
     * instead of offering a save dialog; a bare /media/foo.wav still forces
     * a download, matching every existing link to this route. */
    char query[32];
    bool inline_req = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
                       strstr(query, "inline=1") != NULL;
    if (!inline_req) {
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
    }
    httpd_resp_set_type(req, is_wav_name(name) ? "audio/wav" :
                              is_mp3_name(name) ? "audio/mpeg" : "application/octet-stream");
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    if (has_range) {
        snprintf(cr, sizeof(cr), "bytes %zu-%zu/%zu", start, end, total);
        httpd_resp_set_hdr(req, "Content-Range", cr);
        httpd_resp_set_status(req, "206 Partial Content");
        storage_read_seek(&r, start);
    }

    char chunk[2048];
    size_t remaining = has_range ? (end - start + 1) : SIZE_MAX;
    size_t got;
    esp_err_t send_err = ESP_OK;
    while (remaining > 0 &&
           (got = storage_read_chunk(&r, chunk, (remaining < sizeof(chunk)) ? remaining : sizeof(chunk))) > 0) {
        send_err = httpd_resp_send_chunk(req, chunk, got);
        if (send_err != ESP_OK) break;
        remaining -= got;
        g_webui_progress++;
    }
    storage_read_close(&r);
    if (send_err != ESP_OK) return ESP_FAIL;
    httpd_resp_send_chunk(req, NULL, 0); /* terminate the chunked response */
    return ESP_OK;
}

/* Feeds one input blob through the conversion pipeline in small steps --
 * caps how much a single audio_convert_push() call could ever need to write
 * (see the 4000 Hz floor enforced by the caller: worst case is a 2x
 * upsample, so 128 input bytes at 1 byte/frame (8-bit mono, the smallest
 * possible frame) -> at most 256 output samples, matching pcm_out's size
 * exactly). Small and fixed regardless of caller context so nothing here
 * ever needs a stack buffer sized off the upload itself. */
static size_t convert_and_write(audio_convert_ctx_t *cvt, storage_writer_t *w,
                                  const uint8_t *data, size_t len)
{
    int16_t pcm_out[256];
    const size_t IN_STEP = 128;
    size_t off = 0, data_bytes = 0;
    while (off < len) {
        size_t take = (len - off < IN_STEP) ? len - off : IN_STEP;
        size_t n = audio_convert_push(cvt, data + off, take, pcm_out, 256);
        if (n > 0) {
            storage_write_chunk(w, pcm_out, n * sizeof(int16_t));
            data_bytes += n * sizeof(int16_t);
        }
        off += take;
    }
    return data_bytes;
}

static void wr_u16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Mono 16-bit PCM WAV header, matching recorder.c's build_wav_header (same
 * format, independent copy -- small enough that sharing it isn't worth a
 * cross-component dependency). */
static void build_wav_header(uint8_t *h, uint32_t rate, uint32_t data_bytes)
{
    memcpy(h, "RIFF", 4);      wr_u32le(h + 4, 36 + data_bytes); memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4); wr_u32le(h + 16, 16);
    wr_u16le(h + 20, 1);         /* PCM */
    wr_u16le(h + 22, 1);         /* mono */
    wr_u32le(h + 24, rate);
    wr_u32le(h + 28, rate * 2);  /* byte rate = rate * channels * bytes/sample */
    wr_u16le(h + 32, 2);         /* block align */
    wr_u16le(h + 34, 16);        /* bits/sample */
    memcpy(h + 36, "data", 4); wr_u32le(h + 40, data_bytes);
}

/* Reads the CURRENT part's whole body as text into `out` (NUL-terminated,
 * truncated to fit `cap`) -- for small non-file form fields (code, desc,
 * ...) in a multipart form. Drains the full part even if it's longer than
 * `cap`, so the reader stays correctly positioned for the next part. */
static void read_field_body(multipart_reader_t *mp, char *out, size_t cap)
{
    size_t got = 0;
    uint8_t buf[64];
    size_t n;
    while ((n = multipart_read_body(mp, buf, sizeof(buf))) > 0) {
        size_t space = (cap > got + 1) ? cap - 1 - got : 0;
        size_t take = (n < space) ? n : space;
        if (take > 0) { memcpy(out + got, buf, take); got += take; }
    }
    out[got] = '\0';
}

/* Keeps only [A-Za-z0-9_.-] from `in` (browsers may send a full path in
 * `filename`, and arbitrary punctuation isn't a safe bare storage name),
 * forcing a .wav extension if the result doesn't already have one. Falls
 * back to `fallback` if nothing usable is left. */
static void sanitize_upload_name(const char *in, const char *fallback, char *out, size_t cap)
{
    const char *base = strrchr(in, '/');
    base = base ? base + 1 : in;
    const char *base2 = strrchr(base, '\\');
    if (base2) base = base2 + 1;

    size_t o = 0;
    for (; *base && o + 1 < cap; base++) {
        char c = *base;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        out[o++] = ok ? c : '_';
    }
    out[o] = '\0';
    if (!out[0]) { strncpy(out, fallback, cap - 1); out[cap - 1] = '\0'; return; }
    if (!is_wav_name(out) && !is_mp3_name(out)) {
        size_t len = strlen(out);
        if (len + 4 >= cap) len = (cap > 4) ? cap - 5 : 0;
        memcpy(out + len, ".wav", 5);
    }
}

/* Converts the CURRENT part's body (a WAV file, common sample rates,
 * 8/16/24/32-bit, mono or multi-channel) to 8kHz mono 16-bit PCM via
 * `audio_convert` and streams the result straight into storage under
 * `dest_name` -- never buffers the whole file (this hardware has hard-
 * failed a single ~330KB malloc before). Shared by /operator_upload and
 * /dialcode_upload. Returns NULL on success, else a static error string. */
#ifdef CONFIG_AUDIO_CONVERT_MP3
/* MP3 trial (see audio_convert's Kconfig) -- decodes frame-by-frame from a
 * rolling compressed-bytes buffer (minimp3 needs a few KB of contiguous
 * input per frame, not the whole file) into the same normalize/downmix/
 * LPF/resample pipeline WAV uploads use. `prefetched` is the header-sniff
 * buffer convert_upload_part() already read (up to UPLOAD_HEADER_SCAN_BYTES,
 * <= this function's rolling buffer, so nothing from it is ever dropped). */
#define MP3_ROLLING_BUF_SIZE UPLOAD_HEADER_SCAN_BYTES

static const char *convert_mp3_upload(multipart_reader_t *mp, const char *dest_name,
                                        const uint8_t *prefetched, size_t prefetched_len)
{
    audio_mp3_decoder_t *dec = audio_mp3_decoder_create();
    if (!dec) return "out of memory";

    uint8_t *rbuf = malloc(MP3_ROLLING_BUF_SIZE);
    int16_t *pcm = malloc(AUDIO_CONVERT_MP3_MAX_SAMPLES * sizeof(int16_t));
    if (!rbuf || !pcm) {
        free(rbuf); free(pcm); audio_mp3_decoder_destroy(dec);
        return "out of memory";
    }
    size_t rlen = prefetched_len; /* <= UPLOAD_HEADER_SCAN_BYTES == MP3_ROLLING_BUF_SIZE */
    memcpy(rbuf, prefetched, rlen);
    size_t rpos = 0;
    bool more_input = true;

    bool have_fmt = false;
    audio_convert_ctx_t cvt;
    storage_writer_t w;
    size_t data_bytes = 0;
    const char *err = NULL;

    for (;;) {
        if (rlen - rpos < MP3_ROLLING_BUF_SIZE / 2 && more_input) {
            if (rpos > 0) { memmove(rbuf, rbuf + rpos, rlen - rpos); rlen -= rpos; rpos = 0; }
            size_t n = multipart_read_body(mp, rbuf + rlen, MP3_ROLLING_BUF_SIZE - rlen);
            if (n == 0) more_input = false;
            else rlen += n;
        }
        if (rlen - rpos == 0) break;

        int channels = 0;
        uint32_t rate = 0;
        size_t consumed = 0;
        int samples = audio_mp3_decode_frame(dec, rbuf + rpos, rlen - rpos, pcm,
                                               &channels, &rate, &consumed);
        if (consumed == 0) {
            if (!more_input) break; /* trailing bytes too short for a frame -- done */
            continue; /* top up the buffer next iteration and retry the same bytes */
        }
        rpos += consumed;
        if (samples <= 0) continue; /* skipped an ID3/garbage region */

        if (!have_fmt) {
            audio_convert_fmt_t fmt = {
                .in_rate = rate, .in_channels = (uint16_t)channels, .in_bits = 16, .in_float = false,
            };
            audio_convert_init(&cvt, &fmt);
            if (storage_write_begin_local(dest_name, 0, &w) != ESP_OK) {
                err = "couldn't open storage for writing";
                break;
            }
            uint8_t wav_hdr[44];
            build_wav_header(wav_hdr, AUDIO_CONVERT_OUT_RATE, 0);
            storage_write_chunk(&w, wav_hdr, sizeof(wav_hdr));
            have_fmt = true;
        }
        data_bytes += convert_and_write(&cvt, &w, (const uint8_t *)pcm,
                                          (size_t)samples * channels * sizeof(int16_t));
    }

    free(rbuf);
    free(pcm);
    audio_mp3_decoder_destroy(dec);
    if (err) return err;
    if (!have_fmt) return "not a valid MP3 (no frames decoded)";

    storage_write_end(&w);
    uint8_t sz[4];
    wr_u32le(sz, 36 + (uint32_t)data_bytes); storage_patch(dest_name, 4, sz, 4);
    wr_u32le(sz, (uint32_t)data_bytes);      storage_patch(dest_name, 40, sz, 4);
    return NULL;
}
#endif /* CONFIG_AUDIO_CONVERT_MP3 */

/* The dial codes page's own uploads: already 8 kHz mono mu-law, stored as they are. */
static const char *store_ulaw_part(multipart_reader_t *mp, const char *dest_name,
                                   const uint8_t *header, size_t got, size_t data_len)
{
    if (data_len > MEDIA_UPLOAD_MAX_BYTES) return "too large: 2 MB at most";
    storage_writer_t w;
    if (storage_write_begin_local(dest_name, 44 + data_len, &w) != ESP_OK) return "not enough free space for it";
    uint8_t *chunk = malloc(2048);
    bool ok = chunk && storage_write_chunk(&w, header, got) == ESP_OK;
    size_t n, total = got;
    while (ok && (n = multipart_read_body(mp, chunk, 2048)) > 0) {
        total += n;
        ok = total <= MEDIA_UPLOAD_MAX_BYTES && storage_write_chunk(&w, chunk, n) == ESP_OK;
        g_webui_progress++;
    }
    free(chunk);
    if (!ok || total < 44 + data_len) {
        storage_write_abort(&w);
        return !chunk ? "out of memory" : ok ? "the upload was cut short" : "couldn't save it: storage may be full";
    }
    return storage_write_end(&w) == ESP_OK ? NULL : "couldn't save it: storage may be full";
}

static const char *convert_upload_part_body(multipart_reader_t *mp, const char *dest_name)
{
    uint8_t *header = malloc(UPLOAD_HEADER_SCAN_BYTES);
    if (!header) return "out of memory";
    size_t got = 0;
    while (got < UPLOAD_HEADER_SCAN_BYTES) {
        size_t n = multipart_read_body(mp, header + got, UPLOAD_HEADER_SCAN_BYTES - got);
        if (n == 0) break;
        got += n;
    }

#ifdef CONFIG_AUDIO_CONVERT_MP3
    if (audio_convert_mp3_magic(header, got)) {
        const char *err = convert_mp3_upload(mp, dest_name, header, got);
        free(header);
        return err;
    }
#endif

    audio_wav_info_t wav;
    bool parsed = audio_wav_parse(header, got, &wav);
    if (parsed && wav.audio_format == 7 && wav.channels == 1 && wav.bits_per_sample == 8 &&
        wav.sample_rate == 8000 && wav.data_offset == 44) {
        const char *err = store_ulaw_part(mp, dest_name, header, got, wav.data_bytes);
        free(header);
        return err;
    }
    if (!parsed ||
        (wav.audio_format != 1 && wav.audio_format != 3) ||
        wav.channels == 0 || wav.channels > 8 ||
        (wav.bits_per_sample != 8 && wav.bits_per_sample != 16 &&
         wav.bits_per_sample != 24 && wav.bits_per_sample != 32) ||
        wav.sample_rate < 4000 || wav.sample_rate > 192000 ||
        wav.data_offset >= got) {
        free(header);
        return "not a supported WAV (PCM/float, 8/16/24/32-bit, 4kHz-192kHz)";
    }

    /* Estimate the converted (8kHz mono 16-bit) output size so the eviction
     * cap has something meaningful to work with -- passing 0 here would
     * skip proactively freeing space for a long upload. */
    size_t in_bytes_per_frame = (size_t)wav.channels * (wav.bits_per_sample / 8);
    uint64_t est_out_bytes = in_bytes_per_frame
        ? (uint64_t)wav.data_bytes * AUDIO_CONVERT_OUT_RATE * 2
              / ((uint64_t)in_bytes_per_frame * wav.sample_rate)
        : 0;

    storage_writer_t w;
    if (storage_write_begin_local(dest_name, 44 + (size_t)est_out_bytes, &w) != ESP_OK) {
        free(header);
        return "couldn't open storage for writing";
    }

    /* Placeholder header -- sizes get patched in below once the real
     * converted length is known (same pattern as recorder.c). */
    uint8_t wav_hdr[44];
    build_wav_header(wav_hdr, AUDIO_CONVERT_OUT_RATE, 0);
    storage_write_chunk(&w, wav_hdr, sizeof(wav_hdr));

    audio_convert_ctx_t cvt;
    audio_convert_fmt_t fmt = {
        .in_rate = wav.sample_rate,
        .in_channels = wav.channels,
        .in_bits = wav.bits_per_sample,
        .in_float = (wav.audio_format == 3),
    };
    audio_convert_init(&cvt, &fmt);

    /* Bytes after the WAV header in what we already scanned are the start
     * of the actual audio data -- convert those before pulling any more
     * from the multipart stream. */
    size_t data_bytes = convert_and_write(&cvt, &w, header + wav.data_offset, got - wav.data_offset);

    uint8_t chunk[2048];
    size_t r;
    while ((r = multipart_read_body(mp, chunk, sizeof(chunk))) > 0) {
        data_bytes += convert_and_write(&cvt, &w, chunk, r);
    }
    storage_write_end(&w);

    uint8_t sz[4];
    wr_u32le(sz, 36 + (uint32_t)data_bytes); storage_patch(dest_name, 4, sz, 4);
    wr_u32le(sz, (uint32_t)data_bytes);      storage_patch(dest_name, 40, sz, 4);
    free(header);
    return NULL;
}

/* A connection that drops mid-upload ends the body just as a finished one does
 * (multipart_read_body() returns 0), so the clip would be saved short and
 * reported as fine. Remove it and say so instead. */
static const char *convert_upload_part(multipart_reader_t *mp, const char *dest_name)
{
    const char *err = convert_upload_part_body(mp, dest_name);
    if (!err && mp->failed) {
        storage_delete(dest_name);
        err = "the upload was cut off before it finished (Wi-Fi dropped?): try again";
    }
    return err;
}

/* POST /operator_upload -- multipart, field "file". Fixed target filename,
 * no code/conflict logic at all -- the simplest possible use of
 * convert_upload_part(). */
static esp_err_t operator_upload_handler(httpd_req_t *req)
{
    multipart_reader_t mp;
    if (multipart_reader_init(&mp, req) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected multipart/form-data");
        return ESP_FAIL;
    }

    char part_name[32], filename[64];
    bool wrote = false;
    const char *err_msg = "no file uploaded";

    while (multipart_next_part(&mp, part_name, sizeof(part_name), filename, sizeof(filename)) == ESP_OK) {
        if (strcmp(part_name, "file") == 0 && filename[0]) {
            const char *err = convert_upload_part(&mp, "operator.wav");
            if (err) { err_msg = err; break; }
            wrote = true;
        } else {
            uint8_t scratch[128];
            while (multipart_read_body(&mp, scratch, sizeof(scratch)) > 0) { } /* discard */
        }
    }
    multipart_reader_close(&mp);

    if (!wrote) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err_msg);
        return ESP_FAIL;
    }
    prompts_mark_generated("operator.wav");
    return redirect_to(req, "/settings?tab=dialcodes");
}

/* POST /ota_upload -- multipart, field "file" (a .bin from `idf.py build`).
 * Streams straight into the inactive OTA slot via esp_ota_write() --
 * 2KB chunks, never buffers the whole ~1.4MB image in RAM, same reasoning
 * as every other upload in this file (see multipart.h's doc comment).
 * esp_ota_end() validates the image is a genuine, uncorrupted app image
 * before this commits to booting it. Reboots on success; if the new image
 * never reaches esp_ota_mark_app_valid_cancel_rollback() (app_main.c) --
 * crashes, hangs, whatever -- CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
 * reverts to this slot automatically on the next boot. */
/* Finds board_image_marker's id ("smd4/16MB") in a firmware image streamed
 * through in chunks, carrying a tail across chunk boundaries. */
typedef struct {
    uint8_t carry[64];
    size_t  carry_len;
    char    found[32];   /* "" until the image's id has been seen */
} image_id_scan_t;

static void image_id_scan(image_id_scan_t *s, const uint8_t *data, size_t n)
{
    if (s->found[0]) return;
    const char *m = board_image_marker;
    size_t plen = (size_t)(strchr(m, '\x02') - m) + 1;   /* "\x01AR-BOARD\x02" */
    while (n > 0) {
        uint8_t win[sizeof(s->carry) + 1024];
        size_t wn = s->carry_len;
        memcpy(win, s->carry, wn);
        size_t take = n < sizeof(win) - wn ? n : sizeof(win) - wn;
        memcpy(win + wn, data, take);
        wn += take;
        data += take;
        n -= take;

        size_t keep_from = wn > sizeof(s->carry) ? wn - sizeof(s->carry) : 0;
        for (size_t i = 0; i + plen <= wn; i++) {
            if (win[i] != 0x01 || memcmp(win + i, m, plen) != 0) continue;
            size_t j = i + plen, k = 0;
            /* Only id characters: this ends up in an error message. */
            while (j < wn && (isalnum(win[j]) || win[j] == '_' || win[j] == '/') &&
                   k < sizeof(s->found) - 1) s->found[k++] = (char)win[j++];
            if (j < wn && win[j] == 0x03) {
                s->found[k] = '\0';
                return;
            }
            s->found[0] = '\0';   /* id runs past this window: rescan it next time */
            keep_from = i;
            break;
        }
        s->carry_len = wn - keep_from;
        if (s->carry_len > sizeof(s->carry)) s->carry_len = sizeof(s->carry);
        memmove(s->carry, win + wn - s->carry_len, s->carry_len);
    }
}

static esp_err_t ota_upload_handler(httpd_req_t *req)
{
    multipart_reader_t mp;
    if (multipart_reader_init(&mp, req) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected multipart/form-data");
        return ESP_FAIL;
    }

    char part_name[32], filename[64];
    bool wrote = false;
    bool led_set = false; /* only restore the LED below if OTA_UPDATING was actually entered */
    const char *err_msg = "no file uploaded";
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    bool have_slot = autoupdate_claim_slot();
    if (!have_slot) {
        multipart_reader_close(&mp);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "an automatic update is in progress; try again in a few minutes");
        return ESP_FAIL;
    }

    while (multipart_next_part(&mp, part_name, sizeof(part_name), filename, sizeof(filename)) == ESP_OK) {
        if (strcmp(part_name, "file") == 0 && filename[0]) {
            if (!target) {
                err_msg = "no inactive OTA partition available (see partitions.csv)";
                break;
            }
            esp_ota_handle_t ota_handle = 0;
            /* Erase each sector just before it's written, not the whole 2 MB
             * slot up front: that took several seconds in this (the only web
             * server) task, long enough to trip the task watchdog and for the
             * uploading browser's connection to drop. */
            esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
                err_msg = "failed to start writing to flash (see device log)";
                break;
            }
            /* Visible "don't unplug me" signal for the whole write -- set
             * back to BOARD_LED_OK below on any failure path (upload only
             * ever reaches here with WiFi/webui already up, so that's a
             * safe state to restore); a successful write reboots into the
             * new image shortly after anyway, restarting at BOOTING on its
             * own without needing an explicit reset here. */
            board_led_set_state(BOARD_LED_OTA_UPDATING);
            led_set = true;
            uint8_t chunk[2048];
            size_t n;
            bool write_failed = false;
            image_id_scan_t idscan = {0};
            while ((n = multipart_read_body(&mp, chunk, sizeof(chunk))) > 0) {
                image_id_scan(&idscan, chunk, n);
                if (esp_ota_write(ota_handle, chunk, n) != ESP_OK) { write_failed = true; break; }
            }
            if (write_failed) {
                esp_ota_abort(ota_handle);
                err_msg = "write to flash failed partway through (see device log)";
                break;
            }
            err = esp_ota_end(ota_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
                err_msg = (err == ESP_ERR_OTA_VALIDATE_FAILED)
                    ? "that file isn't a valid firmware image"
                    : "failed to finalize the write (see device log)";
                break;
            }
            /* Only now, before it can boot: is this image for this board?
             * Writing it to the inactive slot was harmless either way. A
             * wrong-board image starts up fine (just with the wrong pins),
             * so rollback wouldn't catch it. */
            if (!idscan.found[0]) {
                ESP_LOGW(TAG, "OTA image has no board id (built before the check)");
                err_msg = "this firmware doesn't say which board it's for (it predates that "
                          "check) -- flash it over USB instead";
                break;
            }
            if (strcmp(idscan.found, BOARD_IMAGE_ID) != 0) {
                ESP_LOGW(TAG, "OTA image is for %s, this board is %s", idscan.found, BOARD_IMAGE_ID);
                static char mismatch[160];
                snprintf(mismatch, sizeof(mismatch), "that firmware is for %.24s, but this board is "
                         BOARD_IMAGE_ID " -- nothing was changed", idscan.found);
                err_msg = mismatch;
                break;
            }
            err = esp_ota_set_boot_partition(target);
            if (err != ESP_OK) {
                err_msg = "image written but couldn't be set as next boot -- try again";
                break;
            }
            wrote = true;
        } else {
            uint8_t scratch[128];
            while (multipart_read_body(&mp, scratch, sizeof(scratch)) > 0) { } /* discard */
        }
    }
    multipart_reader_close(&mp);

    if (!wrote) {
        autoupdate_release_slot();
        if (led_set) board_led_set_state(BOARD_LED_OK); /* only if OTA_UPDATING was actually entered */
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err_msg);
        return ESP_FAIL;
    }

    send_restart_page(req, "Firmware written \xe2\x80\x94 restarting",
        "<p>The board is restarting into the new firmware. If it doesn't start, the board goes "
        "back to the version it was running.</p>", "/settings?tab=hardware", 40, false);
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(300)); /* let the response above actually reach the browser first */
    esp_restart();
    return ESP_OK;
}

/* POST /ota_revert -- manual "go back to the previous firmware" button
 * (Settings -> Hardware -> Firmware, only rendered by append_firmware_card()
 * when the other slot is confirmed ESP_OTA_IMG_VALID). Distinct from the
 * automatic rollback in app_main.c: that one only fires for a new image
 * that never finishes booting; this is for an image that boots fine but
 * still isn't wanted (worse behavior, a field report, second thoughts) --
 * esp_ota_mark_app_invalid_rollback_and_reboot() marks the *currently
 * running* slot invalid and reboots straight into the previous one. It
 * only returns (rather than rebooting) on failure -- e.g. the other slot
 * turned out not to be valid after all -- so this handler only ever sends
 * a response in that error case. */
static esp_err_t ota_revert_handler(httpd_req_t *req)
{
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "ota revert failed: %s", esp_err_to_name(err));
    httpd_resp_set_type(req, "text/plain");
    char msg[160];
    snprintf(msg, sizeof(msg),
             "Revert failed: %s -- no confirmed-good previous firmware slot to fall back to.",
             esp_err_to_name(err));
    httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* POST /dialcode_upload -- multipart, fields (in this order in the HTML
 * forms, so they're parsed before the "file" part streams): "code" (an
 * EXISTING code -- replaces its audio in place, same filename) OR
 * "new_code" + optional "desc" (adds a brand new code, filename derived
 * from the uploaded file's own name). Exactly one of code/new_code should
 * be present -- the Dial Codes tab's two forms each send only one. */
static esp_err_t dialcode_upload_handler(httpd_req_t *req)
{
    multipart_reader_t mp;
    if (multipart_reader_init(&mp, req) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected multipart/form-data");
        return ESP_FAIL;
    }

    char code[24] = {0}, new_code[24] = {0}, desc[64] = {0};
    char part_name[32], filename[64];
    char dest[STORAGE_MAX_NAME] = {0};
    bool wrote = false;
    const char *err_msg = "no file uploaded";

    while (multipart_next_part(&mp, part_name, sizeof(part_name), filename, sizeof(filename)) == ESP_OK) {
        if (strcmp(part_name, "code") == 0) {
            read_field_body(&mp, code, sizeof(code));
        } else if (strcmp(part_name, "new_code") == 0) {
            read_field_body(&mp, new_code, sizeof(new_code));
        } else if (strcmp(part_name, "desc") == 0) {
            read_field_body(&mp, desc, sizeof(desc));
        } else if (strcmp(part_name, "file") == 0 && filename[0]) {
            dialplan_code_normalize(code);
            dialplan_code_normalize(new_code);
            if (new_code[0]) {
                /* Check the code BEFORE writing anything: the file used to be
                 * written first, so a rejected code still left it behind. */
                esp_err_t cerr = dialplan_clip_check_new(new_code);
                if (cerr != ESP_OK) {
                    err_msg = (cerr == ESP_ERR_INVALID_ARG) ? "code must be 2-10 digits, * or #" :
                              (cerr == ESP_ERR_INVALID_STATE) ? code_clash_text() :
                              "dial code limit reached";
                    break;
                }
                char fallback[40];
                snprintf(fallback, sizeof(fallback), "clip_%s.wav", new_code);
                for (char *p = fallback; *p; p++) { /* not allowed in file names */
                    if (*p == '*') *p = 's';
                    if (*p == '#') *p = 'p';
                }
                sanitize_upload_name(filename, fallback, dest, sizeof(dest));
                /* Never reuse a name that's taken: uploading "operator.wav"
                 * or a second "song.wav" overwrote the operator message or
                 * the other clip's audio. Codes are unique, so the fallback
                 * name is too. */
                storage_reader_t probe = {0};
                if (storage_read_open(dest, &probe) == ESP_OK) {
                    storage_read_close(&probe);
                    strlcpy(dest, fallback, sizeof(dest));
                }
            } else if (code[0]) {
                if (dialplan_clip_get_filename(code, dest, sizeof(dest)) != ESP_OK) {
                    err_msg = "code not found";
                    break;
                }
            } else {
                err_msg = "missing code";
                break;
            }

            const char *err;
#ifndef CONFIG_AUDIO_CONVERT_MP3
            if (is_mp3_name(filename)) {   /* the page converts before sending, so this is a script or no JavaScript */
                err = "MP3 files are converted by the web page: add it on Settings -> Dial Codes with JavaScript on";
            } else
#endif
            {
                bool renamed = false;
                if (is_mp3_name(dest)) { /* replacing an MP3: store it as .wav */
                    size_t dl = strlen(dest);
                    memcpy(dest + dl - 4, ".wav", 4);
                    renamed = true;
                }
                err = convert_upload_part(&mp, dest);
                if (!err && renamed && code[0]) dialplan_clip_set_filename(code, dest);
            }
            if (err) { err_msg = err; break; }

            if (new_code[0]) {
                esp_err_t aerr = dialplan_clip_add(new_code, dest, desc[0] ? desc : dest);
                if (aerr != ESP_OK) {
                    /* Audio uploaded fine but the code itself couldn't be
                     * added (bad code / conflict / table full) -- still
                     * leave the file in storage; report the failure rather
                     * than silently dropping it. */
                    err_msg = (aerr == ESP_ERR_INVALID_ARG) ? "code must be 2-10 digits, * or #" :
                              (aerr == ESP_ERR_INVALID_STATE) ? code_clash_text() :
                              "dial code limit reached";
                    break;
                }
            }
            wrote = true;
        } else {
            uint8_t scratch[128];
            while (multipart_read_body(&mp, scratch, sizeof(scratch)) > 0) { } /* discard */
        }
    }
    multipart_reader_close(&mp);

    if (!wrote) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err_msg);
        return ESP_FAIL;
    }
    if (dest[0]) prompts_mark_generated(dest);
    return redirect_to(req, "/settings?tab=dialcodes");
}

/* Upload path for host-generated prompt/clip WAVs (see tools/gen_prompt.py) --
 * PUT/POST the file body to /media/<name> and it lands directly in the
 * storage layer, same place `record`-produced clips live. No auth -- this
 * is a LAN bring-up tool, not a public deployment. */

static esp_err_t media_upload_handler(httpd_req_t *req)
{
    char name[STORAGE_MAX_NAME];
    if (!media_name_from_uri(req->uri, "/media/", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing/too-long filename");
        return ESP_OK;
    }

    size_t total = req->content_len;
    if (total == 0 || total > MEDIA_UPLOAD_MAX_BYTES) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing/oversized Content-Length");
        return ESP_OK;
    }

    /* Streamed straight to flash a few KB at a time -- a whole-file malloc()
     * here doesn't work for real prompt clips (a few seconds of 48kHz 16-bit
     * mono is already a few hundred KB, more than fits alongside WiFi/httpd
     * in free heap). */
    /* ?at=<offset>&total=<bytes>: one piece of a file sent in several requests (dcUp()).
     * ?dest=sd (the dial code's "upload new" box) puts it on the microSD card
     * instead of internal flash. */
    bool want_sd = false;
    size_t at = 0, whole = total;
    {
        char q[64], v[12];
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
            want_sd = httpd_query_key_value(q, "dest", v, sizeof(v)) == ESP_OK && !strcmp(v, "sd");
            if (httpd_query_key_value(q, "at", v, sizeof(v)) == ESP_OK) at = strtoul(v, NULL, 10);
            if (httpd_query_key_value(q, "total", v, sizeof(v)) == ESP_OK) whole = strtoul(v, NULL, 10);
        }
    }
    if (whole > MEDIA_UPLOAD_MAX_BYTES || at > whole || total > whole - at) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad piece, or the file is too big");
        return ESP_OK;
    }
    if (want_sd && !storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no microSD card in this board");
        return ESP_OK;
    }
    bool pieces = total < whole;
    if (pieces) net_job_hold(15000);   /* no check-in or download may pause this server until the pieces stop */
    /* Writing to worn storage keeps the flash so busy that network packets wait in memory, and an
     * upload could take the last of it. The page waits 2 s and sends the piece again (dcUp()). */
    if (pieces && (esp_get_free_heap_size() < 20 * 1024 ||
                   heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 5 * 1024)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_send(req, NULL, 0);
        return ESP_FAIL;   /* closes the connection: the piece's body wasn't read */
    }
    storage_writer_t w;
    size_t have = 0;
    esp_err_t err = at ? storage_write_continue(name, at, want_sd, &w, &have)
                  : want_sd ? storage_write_begin(name, whole, &w)
                            : storage_write_begin_local(name, whole, &w);
    if (at && err == ESP_ERR_INVALID_SIZE) {
        /* An answer or part of a piece got lost: say where to carry on from. */
        char n[12];
        snprintf(n, sizeof(n), "%u", (unsigned)have);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, n);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "upload '%s': write_begin failed: %s", name, esp_err_to_name(err));
        if (err == ESP_ERR_NO_MEM || err == ESP_ERR_INVALID_SIZE) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not enough free space there");
            return ESP_OK;
        }
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    /* Heap, not stack -- the httpd worker task only has a 4KB stack. */
    size_t chunk_cap = 2048;
    char *chunk = malloc(chunk_cap);
    if (!chunk) {
        storage_write_abort(&w);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    size_t received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, chunk, (total - received < chunk_cap) ? total - received : chunk_cap);
        g_webui_progress++;
        if (r <= 0) {
            free(chunk);
            if (pieces) { w.more = true; storage_write_end(&w); }   /* keep it: the page carries on from here */
            else storage_write_abort(&w);
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "upload timed out");
            } else {
                httpd_resp_send_500(req);
            }
            return ESP_FAIL;
        }
        if (storage_write_chunk(&w, chunk, (size_t)r) != ESP_OK) {
            free(chunk);
            storage_write_abort(&w);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        received += (size_t)r;
    }
    free(chunk);
    bool last = at + total >= whole;
    w.more = !last;
    if (storage_write_end(&w) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    if (!last) {
        httpd_resp_sendstr(req, "ok\n");
        return ESP_OK;
    }
    if (strcmp(name, WEATHER_PACK_NAME) == 0) weather_pack_changed();   /* a voice pack put there by hand */

    /* This is the generic "write any named file to storage" endpoint --
     * gen_prompt.py --upload uses it for prompt/clip WAVs, and
     * upload_i18n.py (firmware/bringup/) reuses it as-is for i18n string
     * table JSON files (firmware/assets/i18n/), rather than needing a
     * second upload endpoint. prompts_mark_generated() only means anything
     * for an actual audio file (see prompts.c) -- skip it for anything
     * else so a JSON upload doesn't leave a bogus prompts-tracking entry
     * behind. */
    if (pieces) net_job_hold(0);   /* done */
    if (is_wav_name(name) || is_mp3_name(name)) {
        prompts_mark_generated(name);
    }
    ESP_LOGI(TAG, "uploaded '%s' (%u bytes)", name, (unsigned)whole);
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* POST /prompt_text_set -- form body name=..&text=.. (see append_prompt_field()).
 * Sets/updates the desired spoken text for a clip; doesn't touch the audio
 * itself -- that only changes once gen_prompt.py --sync uploads a WAV under
 * the same name (media_upload_handler above, which calls
 * prompts_mark_generated()). Blank text removes the tracked entry. */
#define PROMPT_FORM_MAX_BODY 1024
static esp_err_t prompt_text_set_handler(httpd_req_t *req)
{
    char body[PROMPT_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);

    char name[PROMPT_NAME_MAX] = {0}, text[PROMPT_TEXT_MAX] = {0};
    form_field(body, "name", name, sizeof(name));
    form_field(body, "text", text, sizeof(text));

    esp_err_t err = prompts_set_text(name, text);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "prompt_text_set '%s' failed: %s", name, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            err == ESP_FAIL ? "Couldn't save the text: internal storage may be full."
                                            : esp_err_to_name(err));
        return ESP_OK;
    }

    /* Bounce back to whichever page sent the form -- this one endpoint
     * serves three different prompt fields (Operator, Record message, and
     * each Dial Codes row), all on the Dial Codes & Prompts settings tab. */
    redirect_to_referer_or(req, "/settings");
    return ESP_OK;
}

static void expand_prompt_vars(const char *in, char *out, size_t len);

/* POST /prompt_tts -- same form as /prompt_text_set: saves the text, then has
 * the VoIP provisioner speak it (voip_prov_tts) and stores the WAV as the
 * prompt's audio. Blocks for the render, a few seconds on a desktop server. */
static esp_err_t prompt_tts_handler(httpd_req_t *req)
{
    char body[PROMPT_FORM_MAX_BODY];
    READ_FORM_OR_RETURN(req, body);
    char name[PROMPT_NAME_MAX] = {0}, text[PROMPT_TEXT_MAX] = {0};
    form_field(body, "name", name, sizeof(name));
    form_field(body, "text", text, sizeof(text));

    snprintf(s_tts_name, sizeof(s_tts_name), "%s", name);
    s_tts_ok = false;
    if (s_regen_running) {
        snprintf(s_tts_msg, sizeof(s_tts_msg), "Busy updating all the spoken audio; try again in a minute");
    } else if (!is_wav_name(name)) {
        snprintf(s_tts_msg, sizeof(s_tts_msg), "Not a prompt");
    } else if (prompts_set_text(name, text) != ESP_OK) {
        snprintf(s_tts_msg, sizeof(s_tts_msg), "Couldn't save the text");
    } else {
        char expanded[PROMPT_TEXT_MAX + 64];
        expand_prompt_vars(text, expanded, sizeof(expanded));
        g_webui_progress++;
        s_tts_ok = voip_prov_tts(expanded, name, s_tts_msg, sizeof(s_tts_msg)) == ESP_OK;
        g_webui_progress++;
        if (s_tts_ok) prompts_mark_generated(name);
    }
    activity_log("Prompt %s: %s", name, s_tts_msg);

    /* Back to the same page, scrolled to this prompt's result. */
    char ref[160] = "/settings", loc[200];
    httpd_req_get_hdr_value_str(req, "Referer", ref, sizeof(ref));
    char *hash = strchr(ref, '#');
    if (hash) *hash = '\0';
    snprintf(loc, sizeof(loc), "%s#tts-%s", ref, name);
    return redirect_to(req, loc);
}

/* True if `req`'s peer address is in the same IPv4 subnet as this board's
 * own WiFi-STA address (peer & netmask == our_ip & netmask). Lets
 * gen_prompt.py --sync skip the setup-password check entirely when it's
 * unmistakably a local, on-LAN caller -- the same trust boundary as every
 * other endpoint on this web UI (nothing else here has auth either). The
 * secret stays meaningful for the case this is really for: a board set up
 * over VPN/port-forward/etc. from off the local network, where "same
 * subnet" naturally fails closed and the password is still required.
 * Best-effort and fails closed (false, i.e. "still require the secret") on
 * anything that doesn't cleanly resolve to an IPv4 peer against our own
 * IPv4 STA netif -- a real IPv6 peer, no STA netif, a lookup error, etc. --
 * so an unexpected setup never silently grants LAN trust it can't verify. */
static bool peer_on_netif(httpd_req_t *req, const char *ifkey)
{
    int sockfd = httpd_req_to_sockfd(req);
    if (sockfd < 0) return false;

    struct sockaddr_in6 peer = {0};
    socklen_t peer_len = sizeof(peer);
    if (getpeername(sockfd, (struct sockaddr *)&peer, &peer_len) != 0) return false;

    /* esp_http_server listens on a single AF_INET6 socket when LWIP_IPV6 is
     * on (it is here) -- real IPv4 peers show up v4-mapped (::ffff:a.b.c.d),
     * not as a plain AF_INET sockaddr. Pull the last 4 bytes out of that
     * form; anything else (a genuine IPv6 peer) has no IPv4 subnet to
     * compare against. */
    static const uint8_t v4_mapped_prefix[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    if (peer.sin6_family != AF_INET6 ||
        memcmp(peer.sin6_addr.s6_addr, v4_mapped_prefix, sizeof(v4_mapped_prefix)) != 0) {
        return false;
    }
    uint32_t peer_ip;
    memcpy(&peer_ip, &peer.sin6_addr.s6_addr[12], sizeof(peer_ip));

    esp_netif_t *nif = esp_netif_get_handle_from_ifkey(ifkey);
    if (!nif) return false;
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(nif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) return false;

    return (peer_ip & ip_info.netmask.addr) == (ip_info.ip.addr & ip_info.netmask.addr);
}

/* In direct mode (the setup AP kept on purpose: BOOT-button hold or "configure
 * directly") a caller on the board's own network counts as local too, so the
 * setup secret isn't needed to load audio. Direct mode lives in RAM only: the
 * next boot is back to normal. */
static bool peer_on_lan(httpd_req_t *req)
{
    return peer_on_netif(req, "WIFI_STA_DEF") || peer_on_netif(req, "ETH_DEF") ||
           (wifi_ap_is_forced() && peer_on_netif(req, "WIFI_AP_DEF"));
}

/* Expands {{boardname}} (case-insensitive, spaces inside the braces
 * allowed, and {{board name}} / {{board_name}} too) in spoken-prompt text. Unknown {{...}} tokens are left as-is. */
static void expand_prompt_vars(const char *in, char *out, size_t len)
{
    char name[32];
    board_name_get(name, sizeof(name));
    size_t o = 0;
    while (*in && o + 1 < len) {
        if (in[0] == '{' && in[1] == '{') {
            const char *p = in + 2;
            while (*p == ' ') p++;
            /* {{boardname}}, also written {{board name}} or {{board_name}} */
            const char *q = NULL;
            if (strncasecmp(p, "board", 5) == 0) {
                q = p + 5;
                while (*q == ' ' || *q == '_' || *q == '-') q++;
                q = strncasecmp(q, "name", 4) == 0 ? q + 4 : NULL;
            }
            if (q) {
                while (*q == ' ') q++;
                if (q[0] == '}' && q[1] == '}') {
                    for (const char *n = name; *n && o + 1 < len; n++) out[o++] = *n;
                    in = q + 2;
                    continue;
                }
            }
        }
        out[o++] = *in++;
    }
    out[o] = '\0';
}

/* GET /api/prompt_requests?secret=... -- lets a host-side script (gen_prompt.py
 * --sync) fetch the list of tracked prompts without needing any other
 * credential on the board. Uses the shared setup password
 * (voip_setup_password(), Settings -> General) -- same "per board, shared with
 * tools you trust" security model, at the user's request. Skipped entirely
 * for same-subnet callers (peer_on_lan()) -- everything else on this UI
 * already trusts the LAN unconditionally, so gating just this one endpoint
 * bought nothing once the settings pages themselves show this same prompt
 * text with no auth at all. Off-LAN callers (VPN/port-forward/etc.) still
 * need it, and get refused outright if it was never set, rather than
 * falling back to "no auth". */
static esp_err_t prompt_requests_json_handler(httpd_req_t *req)
{
    if (!peer_on_lan(req)) {
        const char *want = voip_setup_password();
        if (!want[0]) {
            httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                 "set a setup password first (Settings -> General) "
                                 "-- only needed for off-LAN access, e.g. over a VPN");
            return ESP_OK;
        }

        char query[160], secret[64] = {0};
        if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
            httpd_query_key_value(query, "secret", secret, sizeof(secret));
        }
        if (strcmp(secret, want) != 0) {
            httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "bad secret");
            return ESP_OK;
        }
    }

    /* Heap, not stack -- a list of prompt_entry_t (about 240 bytes each)
     * overflowed the httpd worker task's 8KB stack when it was a local array
     * here (silent corruption/hang, not a clean panic -- see
     * media_upload_handler above for the same fix on the same task). */
    size_t pc = prompts_count();
    prompt_entry_t *list = malloc((pc ? pc : 1) * sizeof(prompt_entry_t));
    if (!list) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t n = prompts_list(list, pc);
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", list[i].name);
        char expanded[PROMPT_TEXT_MAX + 64];
        expand_prompt_vars(list[i].text, expanded, sizeof(expanded));
        cJSON_AddStringToObject(e, "text", expanded);
        cJSON_AddBoolToObject(e, "pending", prompts_text_pending(&list[i]) ||
                                            (list[i].generated && !storage_has_own(list[i].name)));
        cJSON_AddItemToArray(arr, e);
    }
    free(list);
    /* Phrase lists and scavenger hunt clues: made on the computer like the prompts, then uploaded
     * under their clip names (pending = no audio on the board yet). */
    for (int src = 0; src < 2; src++) {
        int cnt = src ? hunt_speech_count() : phrases_speech_count();
        for (int i = 0; i < cnt; i++) {
            char name[32], text[HUNT_TEXT_MAX + 240];
            bool ok = src ? hunt_speech_item(i, name, sizeof(name), text, sizeof(text))
                          : phrases_speech_item(i, name, sizeof(name), text, sizeof(text));
            if (!ok || !text[0]) continue;
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "name", name);
            cJSON_AddStringToObject(e, "text", text);
            cJSON_AddBoolToObject(e, "pending", storage_where(name, NULL) == STORAGE_WHERE_NONE);
            cJSON_AddItemToArray(arr, e);
        }
    }
    char *out = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out ? out : "[]");
    cJSON_Delete(arr);
    free(out);
    return ESP_OK;
}

/* httpd's connection-open hook -- see idle_power_note_activity()'s doc
 * comment and this call site's own comment in webui_start() for why. Must
 * return ESP_OK (any other value tells httpd to close the socket
 * immediately); nothing here can fail. */
static esp_err_t webui_conn_open(httpd_handle_t hd, int sockfd)
{
    (void)hd; (void)sockfd;
    idle_power_note_activity();
    return ESP_OK;
}

/* ---- web password (webauth.h) ----
 * With a password set, every POST and the pages that hand out secrets need
 * a signed-in browser (session cookie) or HTTP Basic auth (scripts: any user
 * name, the web password). Exception: a client on the board's own network
 * during BOOT-button rescue mode -- that takes being at the board, so it's
 * how a forgotten password gets removed. */
#define SESSION_COOKIE "ar_session"

static bool basic_auth_ok(httpd_req_t *req)
{
    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) return false;
    if (strncasecmp(hdr, "Basic ", 6) != 0) return false;
    unsigned char dec[120];
    size_t n = 0;
    if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &n, (const unsigned char *)hdr + 6,
                              strlen(hdr + 6)) != 0) return false;
    dec[n] = '\0';
    char *colon = strchr((char *)dec, ':');
    if (!colon) return false;
    bool ok = webauth_check(colon + 1, NULL) == WEBAUTH_OK;
    memset(dec, 0, sizeof(dec));
    if (!ok) ESP_LOGW(TAG, "wrong web password (Basic auth) for %s", req->uri);
    return ok;
}

static bool request_signed_in(httpd_req_t *req)
{
    if (!webauth_enabled()) return true;
    /* Only the BOOT-button rescue: the same open network also comes up on its
     * own when no saved network is reachable, and that mustn't let a
     * passer-by in. */
    if (wifi_ap_is_forced() && peer_on_netif(req, "WIFI_AP_DEF")) return true;
    char token[WEBAUTH_TOKEN_LEN + 8];
    size_t len = sizeof(token);
    if (httpd_req_get_cookie_val(req, SESSION_COOKIE, token, &len) == ESP_OK &&
        webauth_session_valid(token)) {
        return true;
    }
    return basic_auth_ok(req);
}

/* `then` must be a path on this board: not empty, starting with one '/'. */
static void sanitize_then(char *then, size_t cap)
{
    if (!then || cap == 0) return;
    bool ok = then[0] == '/' && then[1] != '/' && then[1] != '\\';
    for (const char *p = then; ok && *p; p++) ok = (unsigned char)*p > ' ' && *p != '"' && *p != '<';
    if (!ok) strlcpy(then, "/settings", cap);
}

/* The page a refused form came from (Referer), as a path. */
static void referer_path(httpd_req_t *req, char *out, size_t len)
{
    if (!out || len == 0) return;
    char ref[200];
    out[0] = '\0';
    if (httpd_req_get_hdr_value_str(req, "Referer", ref, sizeof(ref)) == ESP_OK) {
        const char *p = strstr(ref, "://");
        p = p ? strchr(p + 3, '/') : NULL;
        if (p) snprintf(out, len, "%s", p);
    }
    sanitize_then(out, len);
}

/* Answers a request that needs a sign-in: a browser navigation (a form
 * submit) goes to the login page and comes back to the page it was on;
 * anything else (fetch(), curl) gets a 401. */
static esp_err_t send_sign_in_needed(httpd_req_t *req)
{
    char mode[16];
    if (httpd_req_get_hdr_value_str(req, "Sec-Fetch-Mode", mode, sizeof(mode)) == ESP_OK &&
        strcmp(mode, "navigate") == 0) {
        char then[160], enc[480], loc[512];
        if (req->method == HTTP_GET) {
            snprintf(then, sizeof(then), "%.159s", req->uri);
            sanitize_then(then, sizeof(then));
        } else {
            referer_path(req, then, sizeof(then));
        }
        url_encode_path(then, enc, sizeof(enc));
        snprintf(loc, sizeof(loc), "/login?then=%s", enc);
        return redirect_to(req, loc);
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "This board has a web password: sign in first "
                            "(or pass it with curl -u admin:PASSWORD).\n");
    return ESP_OK;
}

/* For GET handlers whose page carries secrets: false = answered already. */
static bool require_signed_in(httpd_req_t *req)
{
    if (request_signed_in(req)) return true;
    send_sign_in_needed(req);
    return false;
}

static esp_err_t set_session_cookie(httpd_req_t *req, const char *token, bool clear)
{
    /* httpd keeps a pointer to the header value until the response is sent. */
    static char cookie[128];
    int secs = webauth_session_cookie_secs();   /* -1: until the browser closes */
    if (clear) {
        snprintf(cookie, sizeof(cookie), SESSION_COOKIE "=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    } else if (secs < 0) {
        snprintf(cookie, sizeof(cookie), SESSION_COOKIE "=%s; Path=/; HttpOnly; SameSite=Strict", token);
    } else {
        snprintf(cookie, sizeof(cookie), SESSION_COOKIE "=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict",
                 token, secs);
    }
    return httpd_resp_set_hdr(req, "Set-Cookie", cookie);
}

static esp_err_t login_page_handler(httpd_req_t *req)
{
    char query[256], then[160] = "", err[12] = "", wait[8] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "then", then, sizeof(then)) == ESP_OK) url_decode(then);
        httpd_query_key_value(query, "err", err, sizeof(err));
        httpd_query_key_value(query, "wait", wait, sizeof(wait));
    }
    sanitize_then(then, sizeof(then));
    char ethen[160 * 6];
    html_escape(then, ethen, sizeof(ethen));

    const char *msg = "";
    char msgbuf[96];
    if (strcmp(err, "wrong") == 0) msg = "Wrong password.";
    else if (strcmp(err, "locked") == 0) {
        int secs = atoi(wait);
        snprintf(msgbuf, sizeof(msgbuf), "Too many wrong passwords: try again in %d seconds.",
                 secs > 0 && secs < 10000 ? secs : 30);
        msg = msgbuf;
    }

    char *buf = malloc(PAGE_CHUNK);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    size_t cap = PAGE_VIRTUAL_CAP;   /* streamed: see page_stream_begin() */
    page_stream_t ps;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    page_stream_begin(&ps, req, buf);
    char hint[WEBAUTH_HINT_BYTES + 1];
    webauth_hint_get(hint, sizeof(hint));
    size_t esc_cap = strlen(hint) * 6 + 1;
    char *hint_esc = hint[0] ? malloc(esc_cap) : NULL;
    if (hint_esc) html_escape(hint, hint_esc, esc_cap);
    int off = append_page_head(buf, cap, 0, "Sign in", "", false);
    if (!webauth_enabled()) {
        off = appendf(buf, cap, off,
            "</header><main><div class=\"card\"><h2>Sign in</h2>"
            "<p class=\"hint\">This board has no web password, so there's nothing to sign in to. "
            "<a href=\"%s\">Continue</a></p></div></main></body></html>", ethen);
    } else {
        off = appendf(buf, cap, off,
            "</header><main><div class=\"card\"><h2>Sign in</h2>"
            "<p class=\"hint\">This board has a web password. Settings pages can be viewed without "
            "it; changing anything, and recordings and stored audio, need a sign-in. If you "
            "were changing a setting, make the change again after signing in.</p>"
            "%s%s%s"
            "<form method=\"POST\" action=\"/login\" class=\"settings-form\">"
            "<input type=\"hidden\" name=\"then\" value=\"%s\">"
            "<label>Password <input type=\"password\" name=\"password\" maxlength=\"%d\" "
            "autocomplete=\"current-password\" autofocus required></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Sign in</button></div>"
            "</form>%s%s%s<p class=\"hint\">%s</p></div></main></body></html>",
            msg[0] ? "<p class=\"hint\" style=\"color:var(--red)\">" : "", msg, msg[0] ? "</p>" : "",
            ethen, WEBAUTH_PASSWORD_MAX,
            hint_esc ? "<p class=\"hint\"><b>Forgot it?</b> Hint: " : "", hint_esc ? hint_esc : "",
            hint_esc ? "</p>" : "", WEB_RESET_HINT);
    }
    (void)off;
    esp_err_t r = page_stream_end(&ps);
    free(hint_esc);
    free(buf);
    return r;
}

/* POST /login -- password=..&then=.. */
static esp_err_t login_handler(httpd_req_t *req)
{
    char body[512];
    READ_FORM_OR_RETURN(req, body);
    char password[WEBAUTH_PASSWORD_MAX + 1] = "", then[160] = "";
    form_field(body, "password", password, sizeof(password));
    form_field(body, "then", then, sizeof(then));
    sanitize_then(then, sizeof(then));
    char enc[480], loc[560];
    url_encode_path(then, enc, sizeof(enc));

    int wait = 0;
    webauth_result_t res = webauth_check(password, &wait);
    memset(password, 0, sizeof(password));
    memset(body, 0, sizeof(body));
    if (res == WEBAUTH_OK) {
        char token[WEBAUTH_TOKEN_LEN + 1];
        webauth_session_new(token);
        set_session_cookie(req, token, false);
        ESP_LOGI(TAG, "signed in (session cookie set, %d day(s))", webauth_session_days());
        activity_log("Web UI: signed in");
        return redirect_to(req, then);
    }
    if (res == WEBAUTH_LOCKED) {
        snprintf(loc, sizeof(loc), "/login?err=locked&wait=%d&then=%s", wait, enc);
    } else {
        ESP_LOGW(TAG, "wrong web password on the sign-in page");
        snprintf(loc, sizeof(loc), "/login?err=wrong&then=%s", enc);
    }
    return redirect_to(req, loc);
}

/* POST /logout */
static esp_err_t logout_handler(httpd_req_t *req)
{
    char token[WEBAUTH_TOKEN_LEN + 8];
    size_t len = sizeof(token);
    if (httpd_req_get_cookie_val(req, SESSION_COOKIE, token, &len) == ESP_OK) webauth_session_end(token);
    set_session_cookie(req, NULL, true);
    return redirect_to(req, "/settings?tab=general#security");
}

/* POST /web_password -- action=set&password=..&confirm=.. | action=remove */
static esp_err_t web_password_handler(httpd_req_t *req)
{
    const size_t body_cap = 1400 + WEBAUTH_HINT_BYTES * 3;   /* a hint is UTF-8, %-encoded */
    char *body = malloc(body_cap);
    if (!body) { httpd_resp_send_500(req); return ESP_FAIL; }
    esp_err_t rf = read_form(req, body, body_cap);
    if (rf != ESP_OK) { free(body); return rf == ESP_ERR_INVALID_SIZE ? ESP_OK : ESP_FAIL; }
    char action[12] = "", pw[WEBAUTH_PASSWORD_MAX + 1] = "", confirm[WEBAUTH_PASSWORD_MAX + 1] = "";
    char hint[WEBAUTH_HINT_BYTES + 1] = "";
    char days_s[8] = "";
    bool has_hint = form_field(body, "hint", hint, sizeof(hint));
    form_field(body, "action", action, sizeof(action));
    form_field(body, "password", pw, sizeof(pw));
    form_field(body, "confirm", confirm, sizeof(confirm));
    bool has_days = form_field(body, "days", days_s, sizeof(days_s)) && days_s[0];
    memset(body, 0, body_cap);
    free(body);
    const char *back = "/settings?tab=general#security";

    esp_err_t r = ESP_OK;
    if (strcmp(action, "remove") == 0) {
        webauth_clear();
        activity_log("Web UI: password removed");
        set_session_cookie(req, NULL, true);
        r = redirect_to(req, back);
    } else if (strcmp(action, "duration") == 0) {
        if (!has_days || webauth_set_session_days((uint16_t)atoi(days_s)) != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unsupported sign-in length");
        } else {
            r = redirect_to(req, back);
        }
    } else if (strcmp(action, "hint") == 0) {
        if (webauth_hint_set(hint) != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                "The hint is too long, has odd characters, or is the password itself.");
        } else {
            r = redirect_to(req, back);
        }
    } else if (strcmp(action, "set") != 0 || !pw[0] || strcmp(pw, confirm) != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "The two passwords are empty or don't match -- go back and try again.");
    } else {
        if (has_days) webauth_set_session_days((uint16_t)atoi(days_s));   /* ignored if unsupported */
        if (webauth_set_password(pw) != ESP_OK) {
            httpd_resp_send_500(req);
            r = ESP_FAIL;
        } else {
            if (has_hint && webauth_hint_set(hint) != ESP_OK) {
                ESP_LOGW(TAG, "password set, hint rejected (too long or equals the password)");
                webauth_hint_set("");
            }
            /* Setting it signed everyone out; keep this browser signed in. */
            char token[WEBAUTH_TOKEN_LEN + 1];
            webauth_session_new(token);
            set_session_cookie(req, token, false);
            activity_log("Web UI: password set");
            r = redirect_to(req, back);
        }
    }
    memset(pw, 0, sizeof(pw));
    memset(confirm, 0, sizeof(confirm));
    return r;
}

/* ---- cross-site request guard ----
 * Every POST route goes through post_guard(). Without it, any web page the
 * owner happened to visit could make their browser POST to phone.local
 * behind their back -- change settings, delete recordings, even upload
 * firmware (a no-cors fetch can send a multipart body). Browsers always send
 * Origin on a cross-site POST, so one whose Origin isn't this board is
 * refused. Requests with no Origin (curl, first_setup.py, gen_prompt.py)
 * still work. Doesn't stop DNS rebinding, which needs a malicious DNS
 * server as well. */
static bool same_origin(httpd_req_t *req)
{
    char origin[128], host[96];
    esp_err_t oe = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (oe == ESP_ERR_NOT_FOUND) return true;
    if (oe != ESP_OK) return false;  /* truncated: not one of our own origins */
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
    const char *o = origin;
    if (strncasecmp(o, "http://", 7) == 0) o += 7;
    else if (strncasecmp(o, "https://", 8) == 0) o += 8;
    else return false;              /* "null" (sandboxed frame, file://) and the like */
    return strcasecmp(o, host) == 0;
}

/* DNS rebinding: a web page's own name is made to resolve to this board, so the
 * browser sees the page and the board as one site and the Origin check above
 * passes. The request still names that site in Host, so a POST whose Host
 * isn't an address or one of this board's own names is refused. Only while
 * there's no web password: with one, the attacker's site has no session
 * cookie and gets nowhere (and a board behind someone's reverse proxy, under
 * any name they like, keeps working). Not in the setup network either, where
 * phones open the page under their own captive-portal names. */
static bool host_is_ours(httpd_req_t *req, char *host, size_t host_len)
{
    host[0] = '\0';
    if (webauth_enabled() || wifi_is_provisioning() || wifi_ap_is_forced()) return true;
    if (httpd_req_get_hdr_value_str(req, "Host", host, host_len) != ESP_OK) return true;   /* HTTP/1.0 scripts */
    char h[96];
    snprintf(h, sizeof(h), "%s", host);
    char *colon = strrchr(h, ':');
    if (colon) *colon = '\0';
    if (h[0] && strspn(h, "0123456789.") == strlen(h)) return true;   /* an address can't be rebound */
    static const char *const LOCAL[] = { "", ".local", ".lan", ".home", ".home.arpa", ".internal", ".localdomain", ".fritz.box" };
    /* The name it's set to, and the one it answers to: "phone1" while another board on the network is "phone". */
    char mine[80];
    for (int live = 0; live < 2; live++) {
        if (live) wifi_live_hostname(mine, sizeof(mine));
        else      board_hostname(mine, sizeof(mine));
        size_t ml = strlen(mine);
        if (!ml || strncasecmp(h, mine, ml) != 0) continue;
        for (size_t i = 0; i < sizeof(LOCAL) / sizeof(LOCAL[0]); i++)
            if (strcasecmp(h + ml, LOCAL[i]) == 0) return true;
    }
    return false;
}

/* While a live-audio player is connected the board has almost no memory to spare: serving a page
 * at the same time made the stream stall and could crash the board. So every page but a few tiny
 * ones answers with this short notice (no stylesheet, no other requests) until the stream is
 * stopped. "Enabled" is checked too, so the page you land on right after pressing Stop is the real one. */
static bool livestream_busy(void)
{
    return livestream_enabled() && livestream_status().streaming;
}

static esp_err_t send_stream_notice(httpd_req_t *req)
{
    livestream_status_t st = livestream_status();
    char html[960];
    int n = snprintf(html, sizeof(html),
        "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Live audio streaming</title>"
        "<style>body{font:16px system-ui,sans-serif;max-width:34em;margin:3em auto;padding:0 1em}"
        "button{font-size:16px;padding:.5em 1em}</style>"
        "<h1>Live audio streaming</h1>"
        "<p>Line %d is streaming to %s. While a player is connected the board keeps its memory for "
        "the audio, so it can't serve other pages without dropouts or a restart.</p>"
        "<p>To stream the other line: stop this stream, then turn it on for the other line.</p>"
        "<form method=\"POST\" action=\"/livestream\"><button name=\"action\" value=\"off\">Stop streaming</button></form>",
        st.line + 1, st.client);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, html, clamp_send_len(n, sizeof(html)));
    return ESP_OK;
}


/* What the board is downloading right now, for the waiting pages and GET /api/busy: the text
 * ("" if nothing) and the percent (-1 if unknown). */
static void busy_job(char *what, size_t n, int *pct)
{
    what[0] = '\0';
    *pct = -1;
    char ver[24] = "";
    int up = 0;
    if (autoupdate_downloading(ver, sizeof(ver), &up)) {
        if (ver[0]) { snprintf(what, n, "Downloading firmware %s", ver); *pct = up; }
        else snprintf(what, n, "Checking GitHub for a new release");
        return;
    }
    weather_status_t ws = weather_status();
    if (ws.pack == WEATHER_PACK_INSTALLING) {
        if (ws.pack_bytes) {
            *pct = (int)((uint64_t)ws.pack_done * 100 / ws.pack_bytes);
            snprintf(what, n, "Downloading the weather voice pack: %u of %u KB",
                     (unsigned)(ws.pack_done / 1024), (unsigned)(ws.pack_bytes / 1024));
        } else {
            snprintf(what, n, "Downloading the weather voice pack");
        }
        return;
    }
    if (s_regen_running) {
        size_t got, size;
        voip_prov_tts_progress(&got, &size);
        int at = s_regen_done + 1 > s_regen_total ? s_regen_total : s_regen_done + 1;
        snprintf(what, n, "Making spoken audio: clip %d of %d", at, s_regen_total);
        if (s_regen_total > 0) {
            float f = size ? (got < size ? (float)got / size : 1.f) : 0.f;
            *pct = (int)(100.f * (s_regen_done + f) / s_regen_total);
        }
    }
}

/* GET /api/busy -- {"what":"...","pct":N}, polled by the waiting pages. */
static esp_err_t busy_status_handler(httpd_req_t *req)
{
    char what[80], out[140];
    int pct;
    busy_job(what, sizeof(what), &pct);
    snprintf(out, sizeof(out), "{\"what\":\"%s\",\"pct\":%d}", what, pct);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, out);
}

/* The waiting pages' progress bar, kept current by polling /api/busy; when the job it saw has
 * finished the script reloads the page (the page's own refresh covers a job that ended first). */
#define BUSY_BAR_HTML \
    "<p id=\"bw\"></p><progress id=\"bb\" max=\"100\" style=\"width:100%%;display:none\"></progress>" \
    "<script>(function(){var w=document.getElementById('bw'),b=document.getElementById('bb'),s=0;" \
    "function t(){fetch('/api/busy',{cache:'no-store'}).then(function(r){return r.json();}).then(function(j){" \
    "if(!j.what){if(s)location.reload();else setTimeout(t,4000);return;}s=1;w.textContent=j.what;" \
    "if(j.pct>=0){b.style.display='';b.value=j.pct;w.textContent=j.what+' ('+j.pct+'%%)';}else b.style.display='none';setTimeout(t,2000);})" \
    ".catch(function(){setTimeout(t,4000);});}t();})();</script>"

/* While the board downloads an update itself (autoupdate_downloading()), pages
 * wait: building one takes a large buffer, and a TLS reconnect in the middle of
 * the download then can't get the memory for its handshake (seen 2026-12-20:
 * a page reloaded every 10 s failed a download at 98 percent). This notice is
 * built on the stack and reloads itself every 30 s. */
static esp_err_t send_update_notice(httpd_req_t *req)
{
    char ver[24] = "";
    int pct = 0;
    autoupdate_downloading(ver, sizeof(ver), &pct);
    char what[64];
    if (ver[0]) snprintf(what, sizeof(what), "Downloading %s: %d percent.", ver, pct);
    else snprintf(what, sizeof(what), "Checking GitHub for a new release.");
    char html[1600];
    int n = snprintf(html, sizeof(html),
        "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<meta http-equiv=\"refresh\" content=\"30\"><title>Updating</title>"
        "<style>body{font:16px system-ui,sans-serif;max-width:34em;margin:3em auto;padding:0 1em}</style>"
        "<h1>Updating the firmware</h1><p>%s</p>" BUSY_BAR_HTML
        "<p>The web page waits while the board downloads, so the download has the memory it needs. "
        "This page checks again every 30 seconds. When the download is done the board restarts into "
        "the new version, which takes about a minute.</p>", what);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Retry-After", "30");
    httpd_resp_send(req, html, n < (int)sizeof(html) ? n : (int)sizeof(html) - 1);
    return ESP_OK;
}

/* A full page waits, as a small page built on the stack that reloads itself, while a network call
 * is up or memory is short. A call on a busy board leaves 15-25 KB, and a Settings page costs more
 * than that while it's drawn: one drawn during a call took a payphone to 1.6 KB free, lost 10 % of
 * the call's audio and took 15 s to arrive. Free memory checked when the request comes in can't
 * see that coming, so a call alone is enough. JSON, static files and the favicon still answer. */
#define PAGE_MIN_FREE   (28 * 1024)
/* The largest single buffer a page asks for is 8.2 KB. This was 12 KB, and a board with 48 KB free in
 * pieces of 10 KB (after a download restarted the web server) then showed the waiting page for ever. */
#define PAGE_MIN_BLOCK  (9 * 1024)
/* "Load it anyway" on the waiting page lasts until the next call starts: pages open during this one, as long as
 * memory is above the limits. Those stay: on a two-line board, pages opened one after another during a call
 * took free memory from 45 KB to 6 KB (2026-12-28). */
static bool     s_pages_forced;
static uint32_t s_pages_forced_call;   /* rtp_calls_started() when it was pressed */

static bool pages_forced(void)
{
    if (s_pages_forced && s_pages_forced_call != rtp_calls_started()) s_pages_forced = false;
    return s_pages_forced;
}

static bool network_call_up(void)
{
    for (int l = 0; l < AUDIO_NUM_LINES; l++) {
        rtp_stats_t rs;
        rtp_stats_get(l, &rs);
        if (rs.active) return true;
    }
    return false;
}

static bool page_too_big_now(const char *uri)
{
    if (strncmp(uri, "/api/", 5) == 0 || strncmp(uri, "/static/", 8) == 0 ||
        strcmp(uri, "/favicon.ico") == 0) return false;
    /* The link itself always loads its page, whatever the memory: the user's choice. */
    const char *q = strchr(uri, '?');
    if (q && (strstr(q, "?force=1") || strstr(q, "&force=1"))) {
        s_pages_forced = true;
        s_pages_forced_call = rtp_calls_started();
        return false;
    }
    return (network_call_up() && !pages_forced()) ||
           esp_get_free_heap_size() < PAGE_MIN_FREE ||
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < PAGE_MIN_BLOCK;
}

static esp_err_t send_busy_notice(httpd_req_t *req)
{
    bool call = network_call_up() && !pages_forced();   /* forced: it's memory that's short */
    /* The same page with force=1: loads it now, and the others until the next call. */
    char uri_esc[300];
    html_escape(req->uri, uri_esc, sizeof(uri_esc));
    char html[1900];
    int n = snprintf(html, sizeof(html),
        "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<meta http-equiv=\"refresh\" content=\"10\"><title>Busy</title>"
        "<style>body{font:16px system-ui,sans-serif;max-width:34em;margin:3em auto;padding:0 1em}</style>"
        "<h1>One moment</h1><p>%s</p>" BUSY_BAR_HTML
        "<p>This page waits so the board keeps the memory it needs, and loads by itself as soon as "
        "there's room. It checks again every 10 seconds. A page that was already open keeps "
        "updating.</p>"
        "<p><a href=\"%s%sforce=1\">Load it anyway</a>. Other pages then open too, until the next call, unless memory "
        "runs very low. Drawing a page during a call can break up its audio, and on a busy board "
        "restart it.</p>",
        call ? "A phone on this board is on a call. The page loads when it hangs up." : "This board is short of memory right now.",
        uri_esc, strchr(req->uri, '?') ? "&amp;" : "?");
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Retry-After", "10");
    httpd_resp_send(req, html, n < (int)sizeof(html) ? n : (int)sizeof(html) - 1);
    return ESP_OK;
}

static esp_err_t get_guard(httpd_req_t *req)
{
    if (autoupdate_downloading(NULL, 0, NULL)) return send_update_notice(req);
    if (page_too_big_now(req->uri)) {
        ESP_LOGW(TAG, "page %s waits: %u free, largest block %u", req->uri,
                 (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return send_busy_notice(req);
    }
    if (livestream_busy()) return send_stream_notice(req);
    esp_err_t (*real)(httpd_req_t *) = (esp_err_t (*)(httpd_req_t *))req->user_ctx;
    return real(req);
}

/* The few GET routes that stay available while streaming: small, and a browser asks for them by itself. */
static bool get_ok_while_streaming(const char *uri)
{
    return strcmp(uri, "/api/status") == 0 || strcmp(uri, "/favicon.ico") == 0 ||
           strcmp(uri, "/static/favicon.svg") == 0;
}

static esp_err_t post_guard(httpd_req_t *req)
{
    if (autoupdate_downloading(NULL, 0, NULL)) return send_update_notice(req);
    if (strcmp(req->uri, "/livestream") != 0 && livestream_busy()) return send_stream_notice(req);
    if (!same_origin(req)) {
        char origin[64] = "";
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
        ESP_LOGW(TAG, "refused cross-site POST %s from origin '%s'", req->uri, origin);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "cross-site request refused");
        return ESP_OK;
    }
    char host[96];
    if (!host_is_ours(req, host, sizeof(host))) {
        ESP_LOGW(TAG, "refused POST %s: opened under the name '%s', which isn't this board's", req->uri, host);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
            "This board was opened under a name it doesn't know, so it won't change anything. Open it by its "
            "IP address or its .local name, or set a web password under Settings, General.");
        return ESP_OK;
    }
    /* /hunt_ring and /hunt_peer come from another board, which has no session: trust is the
     * local network, as for board-to-board calls. */
    if (strcmp(req->uri, "/login") != 0 && strcmp(req->uri, "/hunt_ring") != 0 &&
        strcmp(req->uri, "/hunt_peer") != 0 && !request_signed_in(req)) {
        char tok[WEBAUTH_TOKEN_LEN + 8];
        size_t tl = sizeof(tok);
        bool has_cookie = httpd_req_get_cookie_val(req, SESSION_COOKIE, tok, &tl) == ESP_OK;
        ESP_LOGW(TAG, "refused POST %s: not signed in (session cookie %s)", req->uri,
                 has_cookie ? "sent but not valid -- expired, or the board restarted"
                            : "not sent");
        return send_sign_in_needed(req);
    }
    esp_err_t (*real)(httpd_req_t *) = (esp_err_t (*)(httpd_req_t *))req->user_ctx;
    return real(req);
}

/* ---- web server watchdog ----
 * The web server is one task. If it ever wedges (seen twice on 2026-10-11:
 * the TCP connection is accepted, nothing ever answers, the console froze too,
 * and only a RESET press brought it back), an appliance on a shelf should
 * recover by itself. Every WD_PERIOD_MS this queues a no-op onto the server's
 * own task; if that doesn't run AND no transfer made progress for WD_MISSES
 * checks in a row (~100 s), the board restarts. A long download to a slow
 * phone or a firmware upload keeps g_webui_progress moving, so it isn't
 * mistaken for a hang.
 *
 * Deliberately no ESP_LOGx on the way to the restart: if logging is what's
 * stuck, a log call here would hang the watchdog as well. The reason crosses
 * the restart in RTC memory and is logged properly on the next boot. */
#ifdef CONFIG_AUDIO_CONVERT_MP3
#define HTTPD_STACK  32768
#else
#define HTTPD_STACK  16384
#endif
#define HTTPD_START_BLOCK (HTTPD_STACK + 256)   /* one free block this big, or webui_start() doesn't try */
#define WD_PERIOD_MS 20000
#define WD_WAIT_MS   5000
#define WD_MISSES    4
#define WD_MARK      0x57444F47u   /* "WDOG" */

static httpd_handle_t        s_server;
static volatile bool         s_paused;      /* webui_pause(): stopped on purpose, not stuck */
static bool                  s_started_once;
static volatile int64_t      s_wd_alive_us;
static RTC_NOINIT_ATTR uint32_t s_wd_mark;

static void wd_alive_work(void *arg)
{
    (void)arg;
    s_wd_alive_us = esp_timer_get_time();
}

#define STUCK_TASK_US (120 * 1000000LL)

/* Starting the server and the log lines that go with it take more stack than the watchdog has: a log line
 * alone is about 1.8 KB. From the watchdog's own task this crashed the board (2026-12-29, after a voice pack
 * download). So a task of its own does it, which exists only for as long as it takes. */
#define RETRY_STACK 4096
static volatile TaskHandle_t s_retry_waiter;
static volatile bool         s_retry_ok;
static void server_retry_task(void *arg)
{
    (void)arg;
    /* The echo cancellers of idle lines hold some 15 KB each, and may have taken it back in the very place
     * the server's stack was: they lend it for a moment. */
    bool lent = net_job_begin(0);
    if (lent && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= HTTPD_START_BLOCK) {
        net_job_end();
        lent = false;
    }
    bool freed = lent && aec_release_buffers();
    s_retry_ok = webui_start() == ESP_OK;
    if (freed) aec_restore_buffers();
    if (lent) net_job_end();
    ESP_LOGI(TAG, "watchdog: starting the web server again %s (%u bytes of stack to spare)",
             s_retry_ok ? "worked" : "failed", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xTaskNotifyGive(s_retry_waiter);
    vTaskDelete(NULL);
}

static bool server_retry(void)
{
    s_retry_waiter = xTaskGetCurrentTaskHandle();
    s_retry_ok = false;
    if (xTaskCreate(server_retry_task, "web_retry", RETRY_STACK, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS)
        return false;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return s_retry_ok;
}

static void webui_watchdog_task(void *arg)
{
    (void)arg;
    uint32_t seen = g_webui_progress + g_autoupdate_progress;
    int misses = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(WD_PERIOD_MS));
        /* The phone logic and the audio engine each count their loops (every 10 ms, and at least
         * twice a second while audio is paused). One that hasn't moved for two minutes is stuck,
         * and the phone is dead until a restart: restart, and note which it was for the Restarts
         * card. Not during a long job (a format stalls everything for a while), and not for one
         * that never started (0: no codec found, so no audio engine). */
        {
            static uint32_t fsm_seen, aud_seen;
            static int64_t fsm_moved_us, aud_moved_us;
            int64_t now = esp_timer_get_time();
            uint32_t f = telephony_heartbeat(), a = audio_heartbeat();
            if (f != fsm_seen || !f || now < s_long_job_until_us) { fsm_seen = f; fsm_moved_us = now; }
            if (a != aud_seen || !a || now < s_long_job_until_us) { aud_seen = a; aud_moved_us = now; }
            if (now - fsm_moved_us > STUCK_TASK_US || now - aud_moved_us > STUCK_TASK_US) {
                const char *who = now - fsm_moved_us > STUCK_TASK_US ? "tel_fsm" : "audio_io";
                esp_rom_printf("watchdog: task %s hasn't run for 2 minutes -- restarting\n", who);
                board_restart_stuck(who);
            }
        }
        if (s_paused || esp_timer_get_time() < s_long_job_until_us) { misses = 0; continue; }
        if (!s_server) {
            /* Not paused, yet not running: a restart after webui_pause() failed, nearly always for
             * want of one free 16 KB block for its stack (memory fragmented by the job that paused
             * it). Try again each period; if it still can't, restart the board once no phone is in
             * use, which gives the memory back. */
            if (server_retry()) {
                misses = 0;
            } else if (++misses >= WD_MISSES && telephony_restart_ok()) {
                esp_rom_printf("webui watchdog: web server can't start again (memory) -- restarting\n");
                s_wd_mark = WD_MARK;
                esp_restart();
            }
            continue;
        }
        int64_t asked = esp_timer_get_time();
        httpd_queue_work(s_server, wd_alive_work, NULL);
        vTaskDelay(pdMS_TO_TICKS(WD_WAIT_MS));
        bool answered = s_wd_alive_us >= asked;
        bool moving = (g_webui_progress + g_autoupdate_progress) != seen;
        seen = g_webui_progress + g_autoupdate_progress;
        if (answered || moving || esp_timer_get_time() < s_long_job_until_us) {
            if (misses) esp_rom_printf("webui watchdog: web server answering again\n");
            misses = 0;
            continue;
        }
        if (++misses < WD_MISSES) {
            esp_rom_printf("webui watchdog: web server not answering (%d of %d)\n", misses, WD_MISSES);
            continue;
        }
        /* Not in the middle of a call or a running timer, unless it goes on so long that more than
         * the web server may be stuck. */
        if (!telephony_restart_ok() && misses < WD_MISSES * 40) continue;
        esp_rom_printf("webui watchdog: web server stuck for ~%d s -- restarting\n",
                       misses * (WD_PERIOD_MS + WD_WAIT_MS) / 1000);
        s_wd_mark = WD_MARK;
        esp_restart();
    }
}

/* The web server's task stack (32 KB with MP3 support) is the one big unbroken
 * block on a running board. The nightly update stops the server to borrow it
 * for the secure download (autoupdate.c), then starts it again. */
bool webui_pause(void)
{
    if (!s_server) return false;
    s_paused = true;
    httpd_handle_t hd = s_server;
    s_server = NULL;
    if (httpd_stop(hd) != ESP_OK) ESP_LOGW(TAG, "pause: httpd_stop failed");
    vTaskDelay(pdMS_TO_TICKS(300));   /* the stopped task's stack is freed by the idle task */
    ESP_LOGI(TAG, "web server paused");
    return true;
}

bool webui_resume(void)
{
    esp_err_t err = s_server ? ESP_OK : webui_start();
    /* Memory freed by the job may still be on its way back (a task's stack goes at the idle
     * task's next pass): a few quick tries, then the watchdog keeps trying (see above). */
    for (int i = 0; err != ESP_OK && i < 5; i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        err = webui_start();
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "resume: the web server didn't start (%s); the watchdog will retry",
                                esp_err_to_name(err));
    s_paused = false;
    return err == ESP_OK;
}

/* httpd_start() opens its sockets first and leaves them open when its task can't be created (ESP-IDF v5.2.8),
 * so every later try would fail with "address in use" until a restart. Nothing else uses these two ports. */
static void close_leaked_sockets(uint16_t server_port, uint16_t ctrl_port)
{
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
        struct sockaddr_storage a;
        socklen_t len = sizeof(a);
        if (getsockname(fd, (struct sockaddr *)&a, &len) != 0) continue;
        uint16_t port = ntohs(a.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&a)->sin6_port
                                                      : ((struct sockaddr_in *)&a)->sin_port);
        int type = 0, listening = 0;
        socklen_t tl = sizeof(type), ll = sizeof(listening);
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl);
        getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &ll);
        if ((port == server_port && type == SOCK_STREAM && listening) || (port == ctrl_port && type == SOCK_DGRAM))
            close(fd);
    }
}

#if CONFIG_BRINGUP_BENCH_FIXTURE
/* Bench build only: stop the server as a download does and hold so much memory that it can't start again,
 * until called with false. Leaves the rest to the watchdog. */
bool g_bench_skip_check;   /* web_starve 2: let httpd_start() itself run out of memory */
void webui_bench_starve(bool on)
{
    static void *hog[24];
    if (!on) {
        for (int i = 0; i < 24; i++) { free(hog[i]); hog[i] = NULL; }
        return;
    }
    webui_pause();
    for (int i = 0; i < 24 && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) > 12000; i++) hog[i] = malloc(8000);
    s_paused = false;
}
#endif

esp_err_t webui_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* Below the audio player (priority 3, see player.c): a web page is a lot of
     * CPU for a moment, and at the default priority 5 it starved the player
     * and cut the audio out every time a page loaded during a call. The web
     * UI just gets slower while a clip plays. */
    config.task_priority = tskIDLE_PRIORITY + 2;
    config.uri_match_fn = httpd_uri_match_wildcard;
    /* HTTPD_DEFAULT_CONFIG() leaves max_open_sockets at 7 (3 of which are
     * reserved for the server's own internal use, per that field's doc
     * comment in esp_http_server.h -- 4 actually available to clients) and
     * lru_purge_enable at false. Without LRU purging, once those 4 sockets
     * are all holding open (idle keep-alive) connections, every subsequent
     * accept() just fails outright -- "httpd_accept_conn: error in accept"
     * in the log -- rather than the server reclaiming the oldest idle one,
     * and the whole web UI stays unreachable until a client-side timeout
     * eventually closes something. A page pulling in several sub-resources
     * (the Settings page's per-recording <audio> elements, style.css, the
     * page itself) can open more parallel/keep-alive connections than that
     * per browser tab already; this is the officially documented fix
     * (esp_http_server.h's own httpd_sess_iterate() comment: "allow the
     * http server to close our socket if needed (lru_purge_enable)"), not
     * a workaround. Bumping max_open_sockets too, both within
     * CONFIG_LWIP_MAX_SOCKETS' current headroom (10) -- see sdkconfig. */
    config.lru_purge_enable = true;
    config.max_open_sockets = 8;
    /* Any new connection to this server counts as "someone's using the web
     * UI right now" -- see idle_power_note_activity()'s doc comment for
     * why this matters (it postpones/undoes WiFi power-save so browsing
     * Settings doesn't itself get slow). A new httpd connection is a close
     * enough proxy for real activity: a page's own GET plus its
     * style.css/audio sub-requests all open one each in practice, and even
     * a fully idle browser tab's keep-alive connections get recycled often
     * enough (5s recv/send_wait_timeout above) that this fires well within
     * one idle_power TICK_MS of any actual click. */
    config.open_fn = webui_conn_open;
    /* Default is 8 -- we register 65 routes below (two share the media
     * path, one GET, one POST, counted separately) and it keeps growing.
     * Past the cap, httpd_register_uri_handler() just fails per-route, which
     * used to go unchecked below, silently dropping the last couple of
     * routes -- the loop below now at least logs it, but this has already
     * been quietly blown through once (64, with the previous count of 65
     * routes -- the Bluetooth companion merge plus one new small feature
     * pushed it over with zero warning until a live boot log showed
     * ESP_ERR_HTTPD_HANDLERS_FULL). Leaving real headroom this time instead
     * of matching the count exactly. (Blown through again at 96 with 97
     * routes, losing the catch-all route -- each slot is only a few bytes.) */
    config.max_uri_handlers = 176;
    /* Default httpd task stack is 4 KB. Our page handlers stack a few
     * storage_entry_t[32]/dialplan_entry_info_t[40] arrays and then descend
     * into SPIFFS readdir -> esp_flash_read, which is itself stack-hungry;
     * that combination overflowed the 4 KB guard on the Settings page. 8 KB
     * covers that. Only one httpd worker task exists (no concurrent-
     * connection stack multiplication), so this is a one-time cost, not
     * per-request. */
#ifdef CONFIG_AUDIO_CONVERT_MP3
    /* minimp3's own mp3dec_decode_frame() declares a ~16KB
     * `mp3dec_scratch_t` local (grbuf/syn/maindata buffers, see
     * minimp3/minimp3.h) -- confirmed via a live panic + addr2line against
     * the crash PC, not a guess. 16 KB total wasn't enough either; this
     * needs real headroom on top of that ~16KB single local. This is the
     * REAL cost of MP3 support on this hardware (a permanent +24KB on the
     * one always-running httpd task), not the ~23KB flash delta -- see
     * audio_convert's Kconfig help text. */
    config.stack_size = HTTPD_STACK;
#else
    /* 8 KB was sized for SPIFFS-only traversal (see the comment above this
     * block). Confirmed live (2026-08ish): the Dial Codes tab, back when it
     * had a per-row "use existing file" <select> (append_file_select(),
     * removed since -- see this file's own "append_file_select() ...
     * removed" comment), reliably crashed/rebooted a board with a microSD
     * card mounted while the identical request against a board with no
     * card worked fine. Root cause was stack-allocated storage_entry_t
     * arrays stacking up under FATFS/SDMMC (a known heavier stack consumer
     * than SPIFFS in ESP-IDF) on top of settings_page_handler()'s and its
     * callees' own locals -- not confirmed via addr2line the way the MP3
     * case above was (no crash log was available at the time), but stack
     * exhaustion was the only thing that explained "card mounted" being
     * the deciding factor.
     *
     * That specific code path is gone now, and every storage_entry_t
     * listing array in this file is heap-allocated (STORAGE_LIST_MAX's own
     * doc comment), which was motivated by this exact history -- but this
     * task still walks FATFS/SDMMC for every Storage/Recordings/media
     * request, so the underlying "FATFS eats more stack than SPIFFS"
     * exposure hasn't gone away, just the one array-heavy trigger for it.
     * 16 KB is a generous, cheap (one-time, single always-running task)
     * margin against that -- no reason to walk it back now. */
    config.stack_size = HTTPD_STACK;
#endif

    httpd_handle_t server = NULL;
    /* Only with room for the task's stack. Keep the margin small: with 2 KB on top, 17.9 KB free was refused
     * and the board restarted for nothing (2026-12-29). If it fails after all, close_leaked_sockets(). */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#if CONFIG_BRINGUP_BENCH_FIXTURE
    extern bool g_bench_skip_check;
    if (g_bench_skip_check) largest = HTTPD_START_BLOCK;
#endif
    if (largest < HTTPD_START_BLOCK) {
        ESP_LOGW(TAG, "web server not started: the largest free block is %u bytes, it needs %u",
                 (unsigned)largest, (unsigned)HTTPD_START_BLOCK);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        if (err == ESP_ERR_HTTPD_TASK) close_leaked_sockets(config.server_port, config.ctrl_port);
        return err;
    }
    s_server = server;
    if (!s_started_once) {   /* webui_resume() runs this again: the one-time parts only the first time */
        s_started_once = true;
        if (s_wd_mark == WD_MARK && esp_reset_reason() == ESP_RST_SW) {
            ESP_LOGW(TAG, "restarted by the web server watchdog: it had stopped answering");
            activity_log("Restarted: the web server stopped answering for over a minute");
        }
        s_wd_mark = 0;
        xTaskCreate(webui_watchdog_task, "webui_wd", 2048, NULL, tskIDLE_PRIORITY + 2, NULL);
        autoupdate_set_web_hooks(webui_pause, webui_resume);
        weather_set_web_hooks(webui_pause, webui_resume);
        weather_set_busy_hook(telephony_in_use);
        voip_prov_set_busy_hook(telephony_in_use);
        voip_prov_set_web_hooks(webui_pause, webui_resume);
    }

    static httpd_uri_t routes[] = {   /* not const: POST routes get wrapped below */
        { .uri = "/",                .method = HTTP_GET, .handler = index_handler },
        { .uri = "/recordings",      .method = HTTP_GET, .handler = recordings_page_handler },
        { .uri = "/guide",           .method = HTTP_GET, .handler = redirect_to_index_handler },
        { .uri = "/settings",        .method = HTTP_GET, .handler = settings_page_handler },
        { .uri = "/dialplan",        .method = HTTP_GET, .handler = redirect_to_index_handler },
        { .uri = "/static/style.css",.method = HTTP_GET, .handler = static_css_handler },
        { .uri = "/static/tr.js",    .method = HTTP_GET, .handler = static_trjs_handler },
        { .uri = "/static/lang.json",.method = HTTP_GET, .handler = lang_json_handler },
        { .uri = "/static/favicon.svg", .method = HTTP_GET, .handler = favicon_svg_handler },
        { .uri = "/favicon.ico",     .method = HTTP_GET, .handler = favicon_ico_handler },
        { .uri = "/api/status",      .method = HTTP_GET, .handler = status_json_handler },
        { .uri = "/api/tasks",       .method = HTTP_GET, .handler = tasks_json_handler },
        { .uri = "/api/log",         .method = HTTP_GET, .handler = log_handler },
        { .uri = "/api/recordings",  .method = HTTP_GET, .handler = recordings_json_handler },
        { .uri = "/media/*",         .method = HTTP_GET, .handler = media_handler },
        { .uri = "/media/*",         .method = HTTP_POST, .handler = media_upload_handler },
        { .uri = "/media_delete/*",  .method = HTTP_POST, .handler = media_delete_handler },
        { .uri = "/media_delete_bulk", .method = HTTP_POST, .handler = media_delete_bulk_handler },
        { .uri = "/mode_set/*",      .method = HTTP_POST, .handler = mode_set_handler },
        { .uri = "/wifi_set",        .method = HTTP_POST, .handler = wifi_set_handler },
        { .uri = "/wifi_forget",     .method = HTTP_POST, .handler = wifi_forget_handler },
        { .uri = "/api/wifi_scan",   .method = HTTP_GET,  .handler = wifi_scan_json_handler },
        { .uri = "/api/ping_test",   .method = HTTP_GET,  .handler = ping_test_handler },
        { .uri = "/api/wifi_history", .method = HTTP_GET,  .handler = wifi_history_get_handler },
        { .uri = "/wifi_history",    .method = HTTP_POST, .handler = wifi_history_post_handler },
        { .uri = "/wifi_radio",      .method = HTTP_POST, .handler = wifi_radio_post_handler },
        { .uri = "/direct",          .method = HTTP_GET,  .handler = direct_handler },
        { .uri = "/ota_upload",      .method = HTTP_POST, .handler = ota_upload_handler },
        { .uri = "/ota_revert",      .method = HTTP_POST, .handler = ota_revert_handler },
        { .uri = "/wifi_reprovision", .method = HTTP_POST, .handler = wifi_reprovision_handler },
        { .uri = "/factory_reset",   .method = HTTP_POST, .handler = factory_reset_handler },
        { .uri = "/voice_fx_enabled", .method = HTTP_POST, .handler = voice_fx_enabled_handler },
        { .uri = "/jitter_buffer",    .method = HTTP_POST, .handler = jitter_buffer_handler },
        { .uri = "/voice_fx_tune",    .method = HTTP_POST, .handler = voice_fx_tune_handler },
        { .uri = "/fx_key_set",       .method = HTTP_POST, .handler = fx_key_set_handler },
        { .uri = "/alarm_quiet",      .method = HTTP_POST, .handler = alarm_quiet_handler },
        { .uri = "/ring_pattern",     .method = HTTP_POST, .handler = ring_pattern_handler },
        { .uri = "/board_name",      .method = HTTP_POST, .handler = board_name_handler },
        { .uri = "/language_set",    .method = HTTP_POST, .handler = language_set_handler },
        { .uri = "/icon_set",        .method = HTTP_POST, .handler = icon_set_handler },
        { .uri = "/board_hw_set",    .method = HTTP_POST, .handler = board_hw_set_handler },
        { .uri = "/board_type_confirm", .method = HTTP_POST, .handler = board_type_confirm_handler },
        { .uri = "/offhook_alert",   .method = HTTP_POST, .handler = offhook_alert_handler },
        { .uri = "/intercom",        .method = HTTP_POST, .handler = intercom_handler },
        { .uri = "/timezone_set",    .method = HTTP_POST, .handler = timezone_set_handler },
        { .uri = "/timezone_auto",   .method = HTTP_POST, .handler = timezone_auto_handler },
        { .uri = "/tone_lang_set",   .method = HTTP_POST, .handler = tone_lang_set_handler },
        { .uri = "/quiet_hours",     .method = HTTP_POST, .handler = quiet_hours_handler },
        { .uri = "/webhook",         .method = HTTP_POST, .handler = webhook_handler },
        { .uri = "/mqtt",            .method = HTTP_POST, .handler = mqtt_handler },
        { .uri = "/voip_enable",     .method = HTTP_POST, .handler = voip_enable_handler },
        { .uri = "/ha_enable",       .method = HTTP_POST, .handler = ha_enable_handler },
        { .uri = "/osc",             .method = HTTP_POST, .handler = osc_handler },
        { .uri = "/power_warning",   .method = HTTP_POST, .handler = power_warning_handler },
        { .uri = "/memory_warning",  .method = HTTP_POST, .handler = memory_warning_handler },
        { .uri = "/idle_power",      .method = HTTP_POST, .handler = idle_power_settings_handler },
        { .uri = "/answering_machine", .method = HTTP_POST, .handler = answering_machine_handler },
        { .uri = "/record_max_ms",   .method = HTTP_POST, .handler = record_max_ms_handler },
        { .uri = "/dialcode_set_code",      .method = HTTP_POST, .handler = dialcode_set_code_handler },
        { .uri = "/dialcode_set_desc",      .method = HTTP_POST, .handler = dialcode_set_desc_handler },
        { .uri = "/dialcode_add",           .method = HTTP_POST, .handler = dialcode_add_handler },
        { .uri = "/dialcode_set_file",      .method = HTTP_POST, .handler = dialcode_set_file_handler },
        { .uri = "/dialcode_delete/*",      .method = HTTP_POST, .handler = dialcode_delete_handler },
        { .uri = "/fixed_code_set",         .method = HTTP_POST, .handler = fixed_code_set_handler },
        { .uri = "/pin_action_set",         .method = HTTP_POST, .handler = pin_action_set_handler },
        { .uri = "/pin_action_delete/*",    .method = HTTP_POST, .handler = pin_action_delete_handler },
        { .uri = "/pin_action_test/*",      .method = HTTP_POST, .handler = pin_action_test_handler },
        { .uri = "/ha_code_set",            .method = HTTP_POST, .handler = ha_code_set_handler },
        { .uri = "/messages_seen",          .method = HTTP_POST, .handler = messages_seen_handler },
        { .uri = "/callcap_arm",            .method = HTTP_POST, .handler = callcap_arm_handler },
        { .uri = "/callcap_cancel",         .method = HTTP_POST, .handler = callcap_cancel_handler },
        { .uri = "/livestream",             .method = HTTP_POST, .handler = livestream_handler },
        { .uri = "/weather",                .method = HTTP_POST, .handler = weather_handler },
        { .uri = "/dialcode_upload",        .method = HTTP_POST, .handler = dialcode_upload_handler },
        { .uri = "/operator_upload",        .method = HTTP_POST, .handler = operator_upload_handler },
        { .uri = "/prompt_text_set",        .method = HTTP_POST, .handler = prompt_text_set_handler },
        { .uri = "/prompt_tts",             .method = HTTP_POST, .handler = prompt_tts_handler },
        { .uri = "/phrases",                .method = HTTP_POST, .handler = phrases_handler },
        { .uri = "/hunt",                   .method = HTTP_POST, .handler = hunt_handler },
        { .uri = "/hunt_ring",              .method = HTTP_POST, .handler = hunt_ring_handler },
        { .uri = "/hunt_peer",              .method = HTTP_POST, .handler = hunt_peer_handler },
        { .uri = "/hunt_export",            .method = HTTP_GET,  .handler = hunt_export_handler },
        { .uri = "/hunt_audio",             .method = HTTP_GET,  .handler = hunt_audio_handler },
        { .uri = "/nowifi_tone",            .method = HTTP_POST, .handler = nowifi_tone_handler },
        { .uri = "/number_pause",           .method = HTTP_POST, .handler = number_pause_handler },
        { .uri = "/hunt_steps",             .method = HTTP_POST, .handler = hunt_steps_handler },
        { .uri = "/wifi_ap_lock",           .method = HTTP_POST, .handler = wifi_ap_lock_handler },
        { .uri = "/tts_regen",              .method = HTTP_POST, .handler = tts_regen_handler },
        { .uri = "/api/tts_regen",          .method = HTTP_GET,  .handler = tts_regen_status_handler },
        { .uri = "/api/busy",               .method = HTTP_GET,  .handler = busy_status_handler },
        { .uri = "/tts_regen_cancel",       .method = HTTP_POST, .handler = tts_regen_cancel_handler },
        { .uri = "/flashbench",             .method = HTTP_POST, .handler = flashbench_handler },
        { .uri = "/storage_format",         .method = HTTP_POST, .handler = storage_format_handler },
        { .uri = "/storage_restore",        .method = HTTP_POST, .handler = storage_restore_handler },
        { .uri = "/api/storage_backup",     .method = HTTP_GET,  .handler = storage_backup_handler },
        { .uri = "/autoupdate_set",         .method = HTTP_POST, .handler = autoupdate_set_handler },
        { .uri = "/home_number",            .method = HTTP_POST, .handler = home_number_handler },
        { .uri = "/localcall_set",          .method = HTTP_POST, .handler = localcall_set_handler },
        { .uri = "/home_refresh",           .method = HTTP_POST, .handler = home_refresh_handler },
        { .uri = "/api/prompt_requests",    .method = HTTP_GET,  .handler = prompt_requests_json_handler },
        { .uri = "/bt_enable_set",           .method = HTTP_POST, .handler = bt_enable_set_handler },
        { .uri = "/bt_pair",                 .method = HTTP_POST, .handler = bt_pair_handler },
        { .uri = "/bt_config_check",         .method = HTTP_POST, .handler = bt_config_check_handler },
        { .uri = "/selftest_begin",          .method = HTTP_POST, .handler = selftest_begin_handler },
        { .uri = "/selftest_action",         .method = HTTP_POST, .handler = selftest_action_handler },
        { .uri = "/selftest_stimulus",       .method = HTTP_POST, .handler = selftest_stimulus_handler },
        { .uri = "/selftest_answer",         .method = HTTP_POST, .handler = selftest_answer_handler },
        { .uri = "/selftest_save",           .method = HTTP_POST, .handler = selftest_save_handler },
        { .uri = "/voip_set",               .method = HTTP_POST, .handler = voip_set_handler },
        { .uri = "/voip_pt",                .method = HTTP_POST, .handler = voip_pt_handler },
        { .uri = "/voip_check",             .method = HTTP_POST, .handler = voip_check_handler },
        { .uri = "/voip_prov_config",       .method = HTTP_POST, .handler = voip_prov_config_handler },
        { .uri = "/voip_prov_find",         .method = HTTP_POST, .handler = voip_prov_find_handler },
        { .uri = "/voip_prov_line",         .method = HTTP_POST, .handler = voip_prov_line_handler },
        { .uri = "/voip_circle",            .method = HTTP_POST, .handler = voip_circle_handler },
        { .uri = "/join",                   .method = HTTP_GET,  .handler = join_page_handler },
        { .uri = "/voip_join",              .method = HTTP_POST, .handler = voip_join_handler },
        { .uri = "/voip_setup_password",    .method = HTTP_POST, .handler = voip_setup_password_handler },
        { .uri = "/log_level",              .method = HTTP_POST, .handler = log_level_handler },
        { .uri = "/test/mode",              .method = HTTP_POST, .handler = test_mode_handler },
        { .uri = "/test/loopback",          .method = HTTP_POST, .handler = test_loopback_handler },
        { .uri = "/test/tone",              .method = HTTP_POST, .handler = test_tone_handler },
        { .uri = "/test/mic_record",        .method = HTTP_POST, .handler = test_mic_record_handler },
        { .uri = "/test/inject",            .method = HTTP_POST, .handler = test_inject_handler },
        { .uri = "/test/record",            .method = HTTP_POST, .handler = test_record_handler },
        { .uri = "/test/sd",                .method = HTTP_POST, .handler = test_sd_handler },
        { .uri = "/test/ring",              .method = HTTP_POST, .handler = test_ring_handler },
        { .uri = "/test/ring_freq",         .method = HTTP_POST, .handler = test_ring_freq_handler },
        { .uri = "/payphone_enable",        .method = HTTP_POST, .handler = payphone_enable_handler },
        { .uri = "/payphone_set",           .method = HTTP_POST, .handler = payphone_set_handler },
        { .uri = "/payphone_type",          .method = HTTP_POST, .handler = payphone_type_handler },
        { .uri = "/payphone_coin",          .method = HTTP_POST, .handler = payphone_coin_handler },
        { .uri = "/payphone_reset",         .method = HTTP_POST, .handler = payphone_reset_handler },
        { .uri = "/coinboard_set",          .method = HTTP_POST, .handler = coinboard_set_handler },
        { .uri = "/coinboard_test",         .method = HTTP_POST, .handler = coinboard_test_handler },
        { .uri = "/api/coinboard_probe",    .method = HTTP_GET,  .handler = coinboard_probe_handler },
        { .uri = "/coinboard_seen_clear",   .method = HTTP_POST, .handler = coinboard_seen_clear_handler },
        { .uri = "/payphone_free_set",      .method = HTTP_POST, .handler = payphone_free_set_handler },
        { .uri = "/coinboard_bench",        .method = HTTP_POST, .handler = coinboard_bench_handler },
        { .uri = "/coin_capture",           .method = HTTP_POST, .handler = coin_capture_post_handler },
        { .uri = "/api/coin_capture",       .method = HTTP_GET,  .handler = coin_capture_json_handler },
        { .uri = "/api/auxpins",            .method = HTTP_GET,  .handler = auxpins_json_handler },
        { .uri = "/auxpin_set",             .method = HTTP_POST, .handler = auxpin_set_handler },
        { .uri = "/api/payphone",           .method = HTTP_GET,  .handler = payphone_json_handler },
        { .uri = "/test/dtmf",              .method = HTTP_POST, .handler = test_dtmf_handler },
        { .uri = "/api/dtmf_test",          .method = HTTP_GET,  .handler = dtmf_test_json_handler },
        { .uri = "/dtmf_report.txt",        .method = HTTP_GET,  .handler = dtmf_report_handler },
        { .uri = "/test/pulse",             .method = HTTP_POST, .handler = test_pulse_handler },
        { .uri = "/api/pulse_test",         .method = HTTP_GET,  .handler = pulse_test_json_handler },
        { .uri = "/ring_freq",              .method = HTTP_POST, .handler = ring_freq_handler },
        { .uri = "/api/weather",            .method = HTTP_GET,  .handler = weather_json_handler },
        { .uri = "/api/ring_test",          .method = HTTP_GET,  .handler = ring_test_json_handler },
        { .uri = "/test/progress",          .method = HTTP_POST, .handler = test_progress_handler },
        { .uri = "/sd_selftest_ui",         .method = HTTP_POST, .handler = sd_selftest_ui_handler },
        { .uri = "/sd_format",              .method = HTTP_POST, .handler = sd_format_handler },
        { .uri = "/sd_force_format",        .method = HTTP_POST, .handler = sd_force_format_handler },
        { .uri = "/api/voice_fx",           .method = HTTP_GET,  .handler = voice_fx_json_handler },
        { .uri = "/voice_fx_test",          .method = HTTP_POST, .handler = voice_fx_test_handler },
        { .uri = "/speaker_volume_live",    .method = HTTP_POST, .handler = speaker_volume_live_handler },
        { .uri = "/speaker_volume",         .method = HTTP_POST, .handler = speaker_volume_handler },
        { .uri = "/aec_measure",            .method = HTTP_POST, .handler = aec_measure_handler },
        { .uri = "/aec_delay_apply",        .method = HTTP_POST, .handler = aec_delay_apply_handler },
        { .uri = "/aec_enable",             .method = HTTP_POST, .handler = aec_enable_handler },
        { .uri = "/voip_server_script",     .method = HTTP_GET,  .handler = voip_server_script_handler },
        { .uri = "/login",                  .method = HTTP_GET,  .handler = login_page_handler },
        { .uri = "/login",                  .method = HTTP_POST, .handler = login_handler },
        { .uri = "/logout",                 .method = HTTP_POST, .handler = logout_handler },
        { .uri = "/web_password",           .method = HTTP_POST, .handler = web_password_handler },
        { .uri = "/voip_instructions.txt",  .method = HTTP_GET,  .handler = voip_instructions_txt_handler },
        /* Catch-all LAST: captive-portal redirect while provisioning, plain
         * 404 otherwise. The wildcard matcher tries handlers in registration
         * order, so every specific route above still wins. */
        { .uri = "/*",               .method = HTTP_GET, .handler = catchall_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        if (routes[i].method == HTTP_GET && routes[i].handler != get_guard &&
            !get_ok_while_streaming(routes[i].uri)) {
            routes[i].user_ctx = (void *)routes[i].handler;
            routes[i].handler = get_guard;
        }
        if (routes[i].method == HTTP_POST && routes[i].handler != post_guard) {
            routes[i].user_ctx = (void *)routes[i].handler;
            routes[i].handler = post_guard;
        }
        esp_err_t rerr = httpd_register_uri_handler(server, &routes[i]);
        if (rerr != ESP_OK) {
            ESP_LOGE(TAG, "route %s (method %d) failed to register: %s",
                     routes[i].uri, routes[i].method, esp_err_to_name(rerr));
        }
    }
    ESP_LOGI(TAG, "web UI listening on port %d", config.server_port);
    return ESP_OK;
}
