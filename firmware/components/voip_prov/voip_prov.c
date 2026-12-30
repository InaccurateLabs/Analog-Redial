#include "voip_prov.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "board.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "aec.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs.h"
#include "storage.h"
#include "voip.h"
#include "wifi.h"

static const char *TAG = "voip_prov";

#define NVS_NS      "voipprov"
#define URL_LEN     96
#define KEY_LEN     80
#define TOKEN_LEN   72
#define RESP_MAX    1024
#define TIMEOUT_MS  8000

static bool s_loaded;
static long    s_offset;        /* server time minus ours, from server_offset() */
static int64_t s_offset_at_us;  /* when it was fetched (esp_timer), 0 = not yet */
static char s_url[URL_LEN];
static char s_key[KEY_LEN];
static char s_token[TOKEN_LEN];
static char s_pcode[12];          /* invite code from a /join link, used after Register */
static char s_label[2][VOIP_PROV_LABEL_LEN];   /* each line's name, e.g. "Max" */
static int32_t s_nmin = -1, s_nmax = -1;

/* ---- storage ---------------------------------------------------------- */

static void load(void)
{
    if (s_loaded) return;
    s_loaded = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(s_url);   nvs_get_str(h, "url", s_url, &n);
    n = sizeof(s_key);          nvs_get_str(h, "key", s_key, &n);
    n = sizeof(s_token);        nvs_get_str(h, "token", s_token, &n);
    n = sizeof(s_pcode);        nvs_get_str(h, "pcode", s_pcode, &n);
    n = sizeof(s_label[0]);     nvs_get_str(h, "lbl0", s_label[0], &n);
    n = sizeof(s_label[1]);     nvs_get_str(h, "lbl1", s_label[1], &n);
    nvs_get_i32(h, "nmin", &s_nmin);
    nvs_get_i32(h, "nmax", &s_nmax);
    nvs_close(h);
}

static esp_err_t save_str(const char *k, const char *v, char *cache, size_t cache_len)
{
    /* One that doesn't fit the copy kept here would save, work until the next restart, and then not load. */
    if (strlen(v) >= cache_len) return ESP_ERR_INVALID_SIZE;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = v[0] ? nvs_set_str(h, k, v) : nvs_erase_key(h, k);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) snprintf(cache, cache_len, "%s", v);
    return err;
}

const char *voip_prov_url(void) { load(); return s_url; }

bool voip_prov_number_range(int *min, int *max)
{
    load();
    if (s_nmin < 0 || s_nmax < s_nmin) return false;
    *min = (int)s_nmin;
    *max = (int)s_nmax;
    return true;
}

/* Saves number_min/number_max from any provisioner reply that carries them. */
static void note_range(const cJSON *j)
{
    cJSON *lo = cJSON_GetObjectItem(j, "number_min");
    cJSON *hi = cJSON_GetObjectItem(j, "number_max");
    if (!cJSON_IsNumber(lo) || !cJSON_IsNumber(hi)) return;
    int32_t a = (int32_t)lo->valuedouble, b = (int32_t)hi->valuedouble;
    if (a == s_nmin && b == s_nmax) return;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "nmin", a);
    nvs_set_i32(h, "nmax", b);
    nvs_commit(h);
    nvs_close(h);
    s_nmin = a;
    s_nmax = b;
}
bool voip_prov_has_key(void)    { load(); return s_key[0] != '\0'; }
bool voip_prov_enrolled(void)   { load(); return s_token[0] != '\0'; }

esp_err_t voip_prov_set_url(const char *url)
{
    load();
    char clean[URL_LEN];
    snprintf(clean, sizeof(clean), "%s", url);
    size_t n = strlen(clean);
    while (n && (clean[n - 1] == '/' || isspace((unsigned char)clean[n - 1]))) clean[--n] = '\0';
    if (n && strncmp(clean, "http://", 7) != 0 && strncmp(clean, "https://", 8) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(clean, s_url) != 0) {
        save_str("token", "", s_token, sizeof(s_token));
        s_nmin = s_nmax = -1;
        nvs_handle_t h;              /* the old server's number range must not come back at the next start */
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_key(h, "nmin");
            nvs_erase_key(h, "nmax");
            nvs_commit(h);
            nvs_close(h);
        }
        s_offset_at_us = 0;          /* a different server: ask its clock again */
    }
    return save_str("url", clean, s_url, sizeof(s_url));
}

esp_err_t voip_prov_set_key(const char *key)
{
    load();
    const char *dot = strchr(key, '.');
    if (!dot || dot == key || strlen(dot + 1) < 16) return ESP_ERR_INVALID_ARG;
    return save_str("key", key, s_key, sizeof(s_key));
}

esp_err_t voip_prov_set_pending_code(const char *code)
{
    load();
    char clean[12];
    size_t k = 0;
    for (const char *p = code; p && *p && k < sizeof(clean) - 1; p++)
        if (isalnum((unsigned char)*p)) clean[k++] = (char)toupper((unsigned char)*p);
    clean[k] = '\0';
    if (k && k != 8) return ESP_ERR_INVALID_ARG;
    return save_str("pcode", clean, s_pcode, sizeof(s_pcode));
}

const char *voip_prov_pending_code(void) { load(); return s_pcode; }

/* ---- discovery -------------------------------------------------------- */

esp_err_t voip_prov_discover(char *url, size_t url_len, char *name, size_t name_len)
{
    mdns_result_t *res = NULL;
    esp_err_t err = mdns_query_ptr("_redial-prov", "_tcp", 3000, 4, &res);
    if (err != ESP_OK) return err;
    err = ESP_ERR_NOT_FOUND;
    for (mdns_result_t *r = res; r; r = r->next) {
        if (!r->hostname || !r->port) continue;
        snprintf(url, url_len, "http://%s.local:%u", r->hostname, r->port);
        if (name) snprintf(name, name_len, "%s", r->instance_name ? r->instance_name : r->hostname);
        err = ESP_OK;
        break;
    }
    mdns_query_results_free(res);
    return err;
}

/* ---- HTTP + signing --------------------------------------------------- */

static void hex(const uint8_t *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", in[i]);
    out[2 * n] = '\0';
}

/* Sends one request; returns the HTTP status (or -1 when the server can't
 * be reached) and the response body, NUL-terminated, in resp. */
static int http_call(const char *method, const char *path, const char *body,
                     const char *auth_hdr, char *resp, size_t resp_len)
{
    char url[URL_LEN + 32];
    snprintf(url, sizeof(url), "%s%s", s_url, path);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    mem_tls_begin();   /* a web page and this connection take turns when memory is short (aec.h) */
    int blen = body ? (int)strlen(body) : 0;
    if (body) esp_http_client_set_header(c, "Content-Type", "application/json");
    if (auth_hdr) esp_http_client_set_header(c, "Authorization", auth_hdr);

    int status = -1;
    resp[0] = '\0';
    if (esp_http_client_open(c, blen) == ESP_OK) {
        if ((blen == 0 || esp_http_client_write(c, body, blen) == blen) &&
            esp_http_client_fetch_headers(c) >= 0) {   /* no answer at all stays "can't reach", not "HTTP 0" */
            status = esp_http_client_get_status_code(c);
            int got = 0, n;
            while (got < (int)resp_len - 1 &&
                   (n = esp_http_client_read(c, resp + got, resp_len - 1 - got)) > 0) {
                got += n;
            }
            resp[got] = '\0';
        }
    }
    esp_http_client_cleanup(c);
    mem_tls_end();
    return status;
}

/* Server time minus ours, from the unauthenticated info endpoint: lets a
 * board with no clock set still produce timestamps the server accepts. */
static int s_tts = -1;   /* the server offers text-to-speech: -1 not known yet, 0 no, 1 yes */
#define OFFSET_KEEP_US (30LL * 60 * 1000000)   /* how long a fetched clock offset is reused */
static char s_tts_voice[33];

int voip_prov_tts_state(void) { return s_tts; }
const char *voip_prov_tts_voice(void) { return s_tts_voice; }

void voip_prov_tts_tag(const char *voice, const char *text, char *out, size_t out_len)
{
    /* Whitespace collapsed to single spaces, ends trimmed: Python's " ".join(text.split()). */
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    bool started = false, pending_space = false;
    for (const char *p = text; *p; p++) {
        if (isspace((unsigned char)*p)) { pending_space = started; continue; }
        if (pending_space) mbedtls_sha256_update(&ctx, (const unsigned char *)" ", 1);
        mbedtls_sha256_update(&ctx, (const unsigned char *)p, 1);
        started = true;
        pending_space = false;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    char hexd[17];
    hex(digest, 8, hexd);
    snprintf(out, out_len, "redial-tts voice=%s text=%s", voice, hexd);
}

static esp_err_t server_offset(long *offset, char *resp, size_t resp_len)
{
    /* Kept for a while: each fetch is a TLS handshake of its own, and two in a
     * row (this, then the real request) was enough to run a board out of
     * memory. A clock that has moved since is caught by the server's "stale"
     * answer, which signed_post() corrects and retries. */
    int64_t now_us = esp_timer_get_time();
    if (s_offset_at_us && s_tts >= 0 && now_us - s_offset_at_us < OFFSET_KEEP_US) {
        *offset = s_offset;
        return ESP_OK;
    }
    if (http_call("GET", "/api/v1/info", NULL, NULL, resp, resp_len) != 200) return ESP_FAIL;
    cJSON *j = cJSON_Parse(resp);
    cJSON *tts = cJSON_GetObjectItem(j, "tts");
    s_tts = cJSON_IsBool(tts) ? cJSON_IsTrue(tts) : 0;
    /* The voice for this board's language: "tts_voices" maps language to voice. A server that
     * doesn't send it speaks English only, which leaves the voice empty for another language. */
    cJSON *voice = cJSON_GetObjectItem(j, "tts_voice");
    char lang[8];
    board_language_get(lang, sizeof(lang));
    if (strcmp(lang, "en") != 0) voice = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "tts_voices"), lang);
    snprintf(s_tts_voice, sizeof(s_tts_voice), "%s", cJSON_IsString(voice) ? voice->valuestring : "");
    cJSON *t = cJSON_GetObjectItem(j, "server_time");
    esp_err_t err = cJSON_IsNumber(t) ? ESP_OK : ESP_FAIL;
    if (err == ESP_OK) {
        *offset = s_offset = (long)(t->valuedouble - (double)time(NULL));
        s_offset_at_us = now_us;
    }
    cJSON_Delete(j);
    return err;
}

/* Builds the Authorization header for POSTing body to path, as the board
 * (token) if it has one and use_token, otherwise with the enrollment key. */
static bool make_auth(const char *path, const char *body, bool use_token, long offset,
                      char *auth, size_t auth_len)
{
    char ident[48];
    const char *secret;
    size_t secret_len;
    if (use_token && s_token[0]) {
        char serial[16];
        board_serial_str(serial, sizeof(serial));
        for (char *p = serial; *p; p++) *p = (char)tolower((unsigned char)*p);
        snprintf(ident, sizeof(ident), "board:%s", serial);
        secret = s_token;
        secret_len = strlen(s_token);
    } else {
        const char *dot = strchr(s_key, '.');
        if (!dot) return false;
        snprintf(ident, sizeof(ident), "key:%.*s", (int)(dot - s_key), s_key);
        secret = dot + 1;
        secret_len = strlen(secret);
    }

    uint8_t digest[32], rnd[16];
    char body_hash[65], nonce[33], sig[65], ts[16];
    mbedtls_sha256((const unsigned char *)body, strlen(body), digest, 0);
    hex(digest, 32, body_hash);
    esp_fill_random(rnd, sizeof(rnd));
    hex(rnd, sizeof(rnd), nonce);
    snprintf(ts, sizeof(ts), "%ld", (long)time(NULL) + offset);

    char msg[192];
    int mlen = snprintf(msg, sizeof(msg), "POST\n%s\n%s\n%s\n%s", path, ts, nonce, body_hash);
    if (mlen < 0 || mlen >= (int)sizeof(msg)) return false;
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                    (const unsigned char *)secret, secret_len,
                    (const unsigned char *)msg, (size_t)mlen, digest);
    hex(digest, 32, sig);

    snprintf(auth, auth_len, "Redial-HMAC id=\"%s\", ts=\"%s\", nonce=\"%s\", sig=\"%s\"",
             ident, ts, nonce, sig);
    return true;
}

static int signed_post(const char *path, const char *body, bool use_token, long offset,
                       char *resp, size_t resp_len)
{
    char auth[256];
    if (!make_auth(path, body, use_token, offset, auth, sizeof(auth))) return -2;
    int st = http_call("POST", path, body, auth, resp, resp_len);
    if (st == 401) {
        /* Our clock (or the kept offset) is off: the answer carries the
         * server's time, so correct the offset and try once more. */
        cJSON *j = cJSON_Parse(resp);
        const cJSON *e = cJSON_GetObjectItem(j, "error"), *t = cJSON_GetObjectItem(j, "server_time");
        bool stale = cJSON_IsString(e) && strcmp(e->valuestring, "stale") == 0 && cJSON_IsNumber(t);
        if (stale) {
            s_offset = (long)(t->valuedouble - (double)time(NULL));
            s_offset_at_us = esp_timer_get_time();
        }
        cJSON_Delete(j);
        if (stale && make_auth(path, body, use_token, s_offset, auth, sizeof(auth)))
            st = http_call("POST", path, body, auth, resp, resp_len);
    }
    return st;
}

/* Copies the server's own "message" (written for people) into msg, or a
 * generic line if the reply had none. */
static void server_message(const char *resp, int status, char *msg, size_t msg_len)
{
    cJSON *j = cJSON_Parse(resp);
    note_range(j);
    cJSON *m = cJSON_GetObjectItem(j, "message");
    if (cJSON_IsString(m)) snprintf(msg, msg_len, "%s", m->valuestring);
    else if (status < 0) snprintf(msg, msg_len, "Can't reach the provisioner at %s", s_url);
    else snprintf(msg, msg_len, "The provisioner answered HTTP %d", status);
    cJSON_Delete(j);
}

static bool is_auth_rejection(const char *resp)
{
    cJSON *j = cJSON_Parse(resp);
    cJSON *e = cJSON_GetObjectItem(j, "error");
    bool r = cJSON_IsString(e) && (strcmp(e->valuestring, "unknown_id") == 0 ||
                                   strcmp(e->valuestring, "bad_signature") == 0);
    cJSON_Delete(j);
    return r;
}

/* A TLS handshake briefly needs ~45 KB, more than a board has to spare with
 * everything running (measured: setting up a number from the web page took a
 * 1-line board down to 740 bytes free). Like the weather download and the
 * update check, every operation here hands back the echo cancellers' buffers
 * (idle lines only) while it talks to the server. Counted, so the hello task
 * and a web page request can overlap. */
static SemaphoreHandle_t s_tls_mu;
static int               s_tls_users;
static bool              s_tls_aec_freed;

#define NET_JOB_WAIT_MS 120000   /* a background task waits this long for another download to finish */

static void tls_enter(void)
{
    if (!s_tls_mu) s_tls_mu = xSemaphoreCreateMutex();
    xSemaphoreTake(s_tls_mu, portMAX_DELAY);
    if (s_tls_users++ == 0) { mem_job_begin(); s_tls_aec_freed = aec_release_buffers(); }
    xSemaphoreGive(s_tls_mu);
}

static void tls_exit(void)
{
    xSemaphoreTake(s_tls_mu, portMAX_DELAY);
    if (--s_tls_users == 0) {
        if (s_tls_aec_freed) aec_restore_buffers();
        s_tls_aec_freed = false;
        mem_job_end();
    }
    xSemaphoreGive(s_tls_mu);
}

/* Common front half of every operation: config present, server reachable,
 * clock offset known. Returns a response buffer the caller hands to finish(). */
static char *begin(long *offset, char *msg, size_t msg_len)
{
    load();
    if (!s_url[0]) { snprintf(msg, msg_len, "Set the provisioner address first"); return NULL; }
    if (!s_key[0] && !s_token[0]) { snprintf(msg, msg_len, "Enter the enrollment key first"); return NULL; }
    char *resp = malloc(RESP_MAX);
    if (!resp) { snprintf(msg, msg_len, "Out of memory"); return NULL; }
    bool httpd = strcmp(pcTaskGetName(NULL), "httpd") == 0;
    if (!net_job_begin(httpd ? NET_JOB_WAIT_HTTPD_MS : NET_JOB_WAIT_MS)) {
        snprintf(msg, msg_len, "The board is busy with another download: try again in a minute");
        free(resp);
        return NULL;
    }
    tls_enter();
    if (server_offset(offset, resp, RESP_MAX) != ESP_OK) {
        snprintf(msg, msg_len, "Can't reach the provisioner at %s", s_url);
        tls_exit();
        net_job_end();
        free(resp);
        return NULL;
    }
    return resp;
}

/* Back half: the server work is done. */
static void finish(char *resp)
{
    tls_exit();
    net_job_end();
    free(resp);
}

/* Posts with the board token, falling back once to the enrollment key if
 * the server no longer knows the token (state reset, board revoked). */
static int post_with_fallback(const char *path, const char *body, long offset, char *resp)
{
    int st = signed_post(path, body, true, offset, resp, RESP_MAX);
    if (st == 401 && s_token[0] && s_key[0] && is_auth_rejection(resp)) {
        st = signed_post(path, body, false, offset, resp, RESP_MAX);
    }
    return st;
}

static bool digits_only(const char *s)
{
    if (!s[0] || strlen(s) > 10) return false;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return false;
    return true;
}

/* ---- operations ------------------------------------------------------- */

esp_err_t voip_prov_check(const char *number, bool *available, char *msg, size_t msg_len)
{
    *available = false;
    if (!digits_only(number)) { snprintf(msg, msg_len, "Numbers are digits only"); return ESP_ERR_INVALID_ARG; }
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;

    char body[48];
    snprintf(body, sizeof(body), "{\"number\":\"%s\"}", number);
    int st = post_with_fallback("/api/v1/check", body, offset, resp);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(resp);
        note_range(j);
        cJSON *reason = cJSON_GetObjectItem(j, "reason");
        *available = cJSON_IsTrue(cJSON_GetObjectItem(j, "available"));
        const char *r = cJSON_IsString(reason) ? reason->valuestring : "";
        snprintf(msg, msg_len, "%s %s", number,
                 strcmp(r, "yours") == 0 ? "is already yours" : *available ? "is free" : "is taken");
        cJSON_Delete(j);
        err = ESP_OK;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    return err;
}

esp_err_t voip_prov_register(int line, const char *number, char *msg, size_t msg_len)
{
    if (line < 0 || line > 1) return ESP_ERR_INVALID_ARG;
    if (!digits_only(number)) { snprintf(msg, msg_len, "Numbers are digits only"); return ESP_ERR_INVALID_ARG; }
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;

    char serial[16], name[32], clean[32];
    board_serial_str(serial, sizeof(serial));
    for (char *p = serial; *p; p++) *p = (char)tolower((unsigned char)*p);
    board_name_get(name, sizeof(name));
    size_t k = 0;
    for (const char *p = name; *p && k < sizeof(clean) - 1; p++) {
        if (isalnum((unsigned char)*p) || *p == ' ' || *p == '-' || *p == '_') clean[k++] = *p;
    }
    clean[k] = '\0';

    char body[200];
    snprintf(body, sizeof(body),
             "{\"board_id\":\"%s\",\"board_name\":\"%s\",\"line\":%d,\"number\":\"%s\",\"label\":\"%s\"}",
             serial, clean, line, number, s_label[line]);
    int st = post_with_fallback("/api/v1/register", body, offset, resp);

    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(resp);
        note_range(j);
        cJSON *server = cJSON_GetObjectItem(j, "sip_server");
        cJSON *user = cJSON_GetObjectItem(j, "username");
        cJSON *pass = cJSON_GetObjectItem(j, "password");
        cJSON *token = cJSON_GetObjectItem(j, "board_token");
        cJSON *port = cJSON_GetObjectItem(j, "sip_port");
        if (cJSON_IsString(server) && cJSON_IsString(user) && cJSON_IsString(pass)) {
            if (cJSON_IsString(token)) save_str("token", token->valuestring, s_token, sizeof(s_token));
            /* A server on a port other than 5060 is stored as "host:port". */
            char host[64];
            if (cJSON_IsNumber(port) && port->valueint > 0 && port->valueint != 5060 &&
                !strchr(server->valuestring, ':'))
                snprintf(host, sizeof(host), "%s:%d", server->valuestring, port->valueint);
            else
                snprintf(host, sizeof(host), "%s", server->valuestring);
            /* Both lines share one server setting: moving this line to a different
             * server leaves the other line's account pointing at a server that
             * doesn't know it, where it would keep failing to register (and
             * could get the board's address banned). Clear it instead. */
            bool moved = strcmp(host, voip_server()) != 0;
            if (line == 0) voip_set_config(host, user->valuestring, pass->valuestring,
                                           moved ? "" : NULL, moved ? "" : NULL);
            else           voip_set_config(host, moved ? "" : NULL, moved ? "" : NULL,
                                           user->valuestring, pass->valuestring);
            voip_set_enabled(true);
            snprintf(msg, msg_len, "Line %d is now %s", line + 1, user->valuestring);
            ESP_LOGI(TAG, "line %d registered as %s on %s", line, user->valuestring, host);
            err = ESP_OK;
        } else {
            snprintf(msg, msg_len, "The provisioner's reply was missing the account details");
        }
        cJSON_Delete(j);
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    if (err == ESP_OK && s_pcode[0]) {
        /* Set up from a /join link: join the circle it came with, once. */
        char m2[VOIP_PROV_MSG_LEN], code[12];
        snprintf(code, sizeof(code), "%s", s_pcode);
        save_str("pcode", "", s_pcode, sizeof(s_pcode));
        bool joined = voip_prov_circle("join", code, NULL, 0, m2, sizeof(m2)) == ESP_OK;
        size_t n = strlen(msg);
        snprintf(msg + n, msg_len - n, joined ? ". %s" : ". Couldn't join the circle: %s", m2);
    }
    return err;
}

esp_err_t voip_prov_release(int line, char *msg, size_t msg_len)
{
    if (line < 0 || line > 1) return ESP_ERR_INVALID_ARG;
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    if (!s_token[0]) {
        snprintf(msg, msg_len, "This board hasn't registered a number yet");
        finish(resp);
        return ESP_ERR_INVALID_STATE;
    }

    char body[16];
    snprintf(body, sizeof(body), "{\"line\":%d}", line);
    int st = signed_post("/api/v1/release", body, true, offset, resp, RESP_MAX);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        if (line == 0) voip_set_config(NULL, "", "", NULL, NULL);
        else           voip_set_config(NULL, NULL, NULL, "", "");
        snprintf(msg, msg_len, "Released line %d's number", line + 1);
        err = ESP_OK;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    return err;
}

esp_err_t voip_prov_refresh(char *msg, size_t msg_len)
{
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    int st = post_with_fallback("/api/v1/status", "{}", offset, resp);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(resp);
        note_range(j);
        cJSON_Delete(j);
        int lo, hi;
        if (voip_prov_number_range(&lo, &hi)) {
            snprintf(msg, msg_len, "Connected -- this key can register numbers %d to %d", lo, hi);
        } else {
            snprintf(msg, msg_len, "Connected");
        }
        err = ESP_OK;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    return err;
}

/* ---- line names -----------------------------------------------------------
 *
 * A name per line ("Max", "Sam's garage"), separate from the board's own
 * name: the server shows it to the household and circles next to the number,
 * and uses it as caller ID. Kept here and sent with every Register; Save name
 * sends it on its own, without a restart. */

static void clean_text(const char *in, const char *extra, char *out, size_t out_len);

const char *voip_prov_line_label(int line)
{
    load();
    return (line == 0 || line == 1) ? s_label[line] : "";
}

esp_err_t voip_prov_set_label(int line, const char *label, bool has_number, char *msg, size_t msg_len)
{
    if (line != 0 && line != 1) return ESP_ERR_INVALID_ARG;
    load();
    char clean[VOIP_PROV_LABEL_LEN];
    clean_text(label, "&.,()", clean, sizeof(clean));
    /* collapse runs of spaces and trim, as the server does */
    size_t k = 0;
    for (size_t i = 0; clean[i]; i++)
        if (clean[i] != ' ' || (k && clean[k - 1] != ' ')) clean[k++] = clean[i];
    while (k && clean[k - 1] == ' ') k--;
    clean[k] = '\0';
    char key[8];
    snprintf(key, sizeof(key), "lbl%d", line);
    if (save_str(key, clean, s_label[line], sizeof(s_label[line])) != ESP_OK) {
        snprintf(msg, msg_len, "Couldn't save the name");
        return ESP_FAIL;
    }
    if (!s_token[0] || !has_number) {
        snprintf(msg, msg_len, clean[0] ? "Saved. It's sent to the server when you Register"
                                        : "Name cleared");
        return ESP_OK;
    }
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    char body[96];
    snprintf(body, sizeof(body), "{\"line\":%d,\"label\":\"%s\"}", line, clean);
    int st = signed_post("/api/v1/label", body, true, offset, resp, RESP_MAX);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        snprintf(msg, msg_len, clean[0] ? "Saved. Your household and circles see this line as %s"
                                        : "Name cleared", clean);
        err = ESP_OK;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    return err;
}

/* ---- circles ------------------------------------------------------------
 *
 * On a server with circles on, a board can call its own household (boards
 * enrolled with the same key) and the members of its circles. The list is
 * kept in a small file, not in memory, and fetched again after every change
 * or when the page's Refresh button is pressed. */

#define CIRCLES_FILE      ".circles.json"
#define CIRCLES_RESP_MAX  4096

/* Keeps only what the page shows: {"h":[member...],"c":[{"id","name","m":[member...]}]},
 * member = {"n": name, "num": [numbers], "me": bool, "lb": {number: line name}
 * (if any), "l": listed (this board's own entry in a circle only)}. */
static cJSON *compact_members(const cJSON *arr)
{
    cJSON *out = cJSON_CreateArray();
    const cJSON *m;
    cJSON_ArrayForEach(m, arr) {
        cJSON *o = cJSON_CreateObject();
        const cJSON *n = cJSON_GetObjectItem(m, "name");
        cJSON_AddStringToObject(o, "n", cJSON_IsString(n) ? n->valuestring : "");
        cJSON_AddItemToObject(o, "num", cJSON_Duplicate(cJSON_GetObjectItem(m, "numbers"), true));
        cJSON_AddBoolToObject(o, "me", cJSON_IsTrue(cJSON_GetObjectItem(m, "me")));
        const cJSON *labels = cJSON_GetObjectItem(m, "labels"), *listed = cJSON_GetObjectItem(m, "listed");
        if (cJSON_IsObject(labels) && labels->child)
            cJSON_AddItemToObject(o, "lb", cJSON_Duplicate(labels, true));
        if (cJSON_IsBool(listed)) cJSON_AddBoolToObject(o, "l", cJSON_IsTrue(listed));
        cJSON_AddItemToArray(out, o);
    }
    return out;
}

esp_err_t voip_prov_circles_refresh(char *msg, size_t msg_len)
{
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    if (!s_token[0]) {
        snprintf(msg, msg_len, "Register a number on this board first");
        finish(resp);
        return ESP_ERR_INVALID_STATE;
    }
    char *big = malloc(CIRCLES_RESP_MAX);
    if (!big) { finish(resp); snprintf(msg, msg_len, "Out of memory"); return ESP_ERR_NO_MEM; }
    int st = signed_post("/api/v1/status", "{}", true, offset, big, CIRCLES_RESP_MAX);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(big);
        if (!j) {
            snprintf(msg, msg_len, "The server's circle list was too long to read");
        } else if (!cJSON_IsTrue(cJSON_GetObjectItem(j, "circles_on"))) {
            storage_delete(CIRCLES_FILE);
            snprintf(msg, msg_len, "This server doesn't use circles: every board on it can call every other");
            err = ESP_ERR_NOT_SUPPORTED;
        } else {
            cJSON *out = cJSON_CreateObject();
            cJSON_AddItemToObject(out, "h", compact_members(cJSON_GetObjectItem(j, "household")));
            cJSON *cs = cJSON_AddArrayToObject(out, "c");
            const cJSON *c;
            cJSON_ArrayForEach(c, cJSON_GetObjectItem(j, "circles")) {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddItemToObject(o, "id", cJSON_Duplicate(cJSON_GetObjectItem(c, "id"), false));
                cJSON_AddItemToObject(o, "name", cJSON_Duplicate(cJSON_GetObjectItem(c, "name"), false));
                cJSON_AddItemToObject(o, "m", compact_members(cJSON_GetObjectItem(c, "members")));
                cJSON_AddItemToArray(cs, o);
            }
            char *txt = cJSON_PrintUnformatted(out);
            cJSON_Delete(out);
            if (txt && storage_write(CIRCLES_FILE, txt, strlen(txt)) == ESP_OK) {
                snprintf(msg, msg_len, "Up to date");
                err = ESP_OK;
            } else {
                snprintf(msg, msg_len, "Couldn't save the circle list");
            }
            free(txt);
        }
        cJSON_Delete(j);
    } else {
        server_message(big, st, msg, msg_len);
    }
    free(big);
    finish(resp);
    return err;
}

char *voip_prov_circles_load(void)
{
    storage_reader_t r;
    if (storage_read_open(CIRCLES_FILE, &r) != ESP_OK) return NULL;
    size_t n = storage_read_size(&r);
    char *txt = (n && n < CIRCLES_RESP_MAX) ? malloc(n + 1) : NULL;
    if (txt) {
        size_t got = storage_read_chunk(&r, txt, n);
        txt[got] = '\0';
    }
    storage_read_close(&r);
    return txt;
}

/* Letters, digits, spaces, ' _ - only (plus `extra`): safe to put in JSON as-is. */
static void clean_text(const char *in, const char *extra, char *out, size_t out_len)
{
    size_t k = 0;
    for (const char *p = in; p && *p && k < out_len - 1; p++) {
        if (isalnum((unsigned char)*p) || *p == ' ' || *p == '\'' || *p == '_' || *p == '-'
            || (extra && strchr(extra, *p))) out[k++] = *p;
    }
    out[k] = '\0';
}

static void clean_name(const char *in, char *out, size_t out_len)
{
    clean_text(in, NULL, out, out_len);
}

static bool circle_id_ok(const char *id)
{
    if (!id || id[0] != 'c' || strlen(id) != 9) return false;
    for (const char *p = id + 1; *p; p++) if (!isxdigit((unsigned char)*p)) return false;
    return true;
}

esp_err_t voip_prov_circle(const char *action, const char *arg, char *code, size_t code_len,
                           char *msg, size_t msg_len)
{
    char body[128], clean[40];
    const char *path;
    if (code && code_len) code[0] = '\0';
    if (strcmp(action, "create") == 0) {
        clean_name(arg, clean, sizeof(clean));
        if (!clean[0]) { snprintf(msg, msg_len, "Give the circle a name"); return ESP_ERR_INVALID_ARG; }
        path = "/api/v1/circle/create";
        snprintf(body, sizeof(body), "{\"name\":\"%s\"}", clean);
    } else if (strcmp(action, "invite") == 0 || strcmp(action, "leave") == 0) {
        if (!circle_id_ok(arg)) return ESP_ERR_INVALID_ARG;
        path = strcmp(action, "invite") == 0 ? "/api/v1/circle/invite" : "/api/v1/circle/leave";
        snprintf(body, sizeof(body), "{\"circle\":\"%s\"}", arg);
    } else if (strcmp(action, "member") == 0) {
        /* arg = "<circle id>|<1 listed, 0 not>" */
        char id[12] = "";
        const char *p1 = arg ? strchr(arg, '|') : NULL;
        if (!p1 || p1 - arg >= (int)sizeof(id) || !p1[1]) return ESP_ERR_INVALID_ARG;
        memcpy(id, arg, p1 - arg);
        id[p1 - arg] = '\0';
        if (!circle_id_ok(id)) return ESP_ERR_INVALID_ARG;
        path = "/api/v1/circle/member";
        snprintf(body, sizeof(body), "{\"circle\":\"%s\",\"listed\":%s}",
                 id, p1[1] == '1' ? "true" : "false");
    } else if (strcmp(action, "join") == 0) {
        size_t k = 0;
        for (const char *p = arg; p && *p && k < sizeof(clean) - 1; p++)
            if (isalnum((unsigned char)*p)) clean[k++] = (char)toupper((unsigned char)*p);
        clean[k] = '\0';
        if (k != 8) { snprintf(msg, msg_len, "An invite code is 8 letters and digits, like ABCD-2345"); return ESP_ERR_INVALID_ARG; }
        path = "/api/v1/circle/join";
        snprintf(body, sizeof(body), "{\"code\":\"%s\"}", clean);
    } else {
        return ESP_ERR_INVALID_ARG;
    }

    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    if (!s_token[0]) {
        snprintf(msg, msg_len, "Register a number on this board first");
        finish(resp);
        return ESP_ERR_INVALID_STATE;
    }
    int st = signed_post(path, body, true, offset, resp, RESP_MAX);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(resp);
        const cJSON *name = cJSON_GetObjectItem(j, "name");
        const char *nm = cJSON_IsString(name) ? name->valuestring : "the circle";
        if (strcmp(action, "invite") == 0) {
            const cJSON *c = cJSON_GetObjectItem(j, "code");
            if (code && cJSON_IsString(c)) snprintf(code, code_len, "%s", c->valuestring);
            snprintf(msg, msg_len, "Invite code for %s: %s", nm, cJSON_IsString(c) ? c->valuestring : "?");
        } else if (strcmp(action, "join") == 0) {
            snprintf(msg, msg_len, "You're in %s", nm);
        } else if (strcmp(action, "create") == 0) {
            snprintf(msg, msg_len, "Made %s. Invite people with its Invite button", nm);
        } else if (strcmp(action, "member") == 0) {
            snprintf(msg, msg_len, cJSON_IsTrue(cJSON_GetObjectItem(j, "listed"))
                     ? "Saved. %s's members see this board"
                     : "Saved. %s's members don't see this board in their list", nm);
        } else {
            snprintf(msg, msg_len, "You've left the circle");
        }
        cJSON_Delete(j);
        err = ESP_OK;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    if (err == ESP_OK && strcmp(action, "invite") != 0) {
        char m2[VOIP_PROV_MSG_LEN];
        voip_prov_circles_refresh(m2, sizeof(m2));   /* the page shows the new list */
    }
    return err;
}

/* ---- hello: keep this board's address on the server's allowlist ---------
 *
 * An internet server only lets SIP and call audio in from addresses that a
 * board has vouched for with a signed request (the provisioner's allowlist).
 * Registering a number adds the address; hello keeps it there: after Wi-Fi
 * connects, once a day (entries expire after 14 days), and when a line has
 * stopped registering for a few minutes (the home's address changed). A
 * provisioner without an allowlist just answers allowed:false. */

#define HELLO_EVERY_S     (72 * 3600)   /* the server keeps an address 14 days */
#define HELLO_RETRY_S     (10 * 60)    /* after a hello that failed */
#define HELLO_UNREG_S     (3 * 60)     /* a line unregistered this long asks for one */
#define HELLO_UNREG_GAP_S (30 * 60)    /* ...but not more often than this while it stays down */
#define HELLO_BOOT_WAIT_S (3 * 60)     /* let startup's own allocations settle first */
#define HELLO_MIN_FREE    (48 * 1024)  /* a TLS handshake briefly needs ~45 KB (measured: a 2-line board
                                          went from 45 KB free to 252 bytes); same as the update check */
#define HELLO_MIN_BLOCK   (12 * 1024)
#define HELLO_STACK       6144         /* measured use ~3.4 KB */
#define CLOCK_SET_AFTER   1767225600   /* 2026-01-01: before that the clock isn't set, and the
                                          server's certificate would look not yet valid */

static int64_t       s_hello_ok_us, s_hello_try_us, s_unreg_since_us;   /* 0 = never / not now */
static volatile bool s_hello_running;
static char          s_hello_status[VOIP_PROV_MSG_LEN];
static esp_timer_handle_t s_hello_timer;

esp_err_t voip_prov_hello(char *msg, size_t msg_len)
{
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    char body[64];
    snprintf(body, sizeof(body), "{\"fw\":\"%.40s\"}", esp_app_get_description()->version);
    int st = post_with_fallback("/api/v1/hello", body, offset, resp);
    esp_err_t err = ESP_FAIL;
    if (st == 200) {
        cJSON *j = cJSON_Parse(resp);
        cJSON *ip = cJSON_GetObjectItem(j, "ip");
        if (cJSON_IsTrue(cJSON_GetObjectItem(j, "allowed"))) {
            snprintf(msg, msg_len, "The server lets this board in from %s",
                     cJSON_IsString(ip) ? ip->valuestring : "its current address");
        } else {
            snprintf(msg, msg_len, "Connected (this server doesn't use an allowlist)");
        }
        cJSON_Delete(j);
        err = ESP_OK;
    } else if (st == 404) {
        snprintf(msg, msg_len, "Connected (this provisioner is older and has no allowlist)");
        err = ESP_ERR_NOT_SUPPORTED;
    } else {
        server_message(resp, st, msg, msg_len);
    }
    finish(resp);
    return err;
}

const char *voip_prov_hello_status(void) { return s_hello_status; }

static bool (*s_web_pause)(void);
static bool (*s_web_resume)(void);
void voip_prov_set_web_hooks(bool (*pause)(void), bool (*resume)(void)) { s_web_pause = pause; s_web_resume = resume; }
static bool (*s_line_busy)(void);
void voip_prov_set_busy_hook(bool (*busy)(void)) { s_line_busy = busy; }

static void hello_task(void *arg)
{
    (void)arg;
    char msg[VOIP_PROV_MSG_LEN];
    if (!net_job_begin(NET_JOB_WAIT_MS)) {   /* before pausing the web page: see aec.h */
        s_hello_try_us = esp_timer_get_time();
        snprintf(s_hello_status, sizeof(s_hello_status), "Waiting for another download to finish");
        s_hello_running = false;
        vTaskDelete(NULL);
        return;
    }
    if (s_line_busy && s_line_busy()) {      /* a handset went up while this waited its turn */
        net_job_end();
        s_hello_running = false;             /* s_hello_try_us untouched: the next tick looks again */
        vTaskDelete(NULL);
        return;
    }
    tls_enter();   /* hand back the echo cancellers' buffers before measuring */
    /* The handshake's peak (about 45 KB) is what takes the board's free memory to its lowest. The web page's
     * task and the page being sent hold ~20 KB of that: stop it for the few seconds the check-in takes. */
    bool web_paused = s_web_pause && s_web_pause();
    esp_err_t err;
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < HELLO_MIN_FREE ||
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < HELLO_MIN_BLOCK) {
        snprintf(msg, sizeof(msg), "Waiting for enough free memory (%u KB free, largest block %u KB)",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
        err = ESP_ERR_NO_MEM;
    } else {
        err = voip_prov_hello(msg, sizeof(msg));
    }
    if (web_paused && s_web_resume) s_web_resume();
    tls_exit();
    net_job_end();
    int64_t now = esp_timer_get_time();
    s_hello_try_us = now;
    if (err == ESP_OK || err == ESP_ERR_NOT_SUPPORTED) s_hello_ok_us = now;
    if (err == ESP_OK) ESP_LOGI(TAG, "hello: %s", msg);
    else               ESP_LOGW(TAG, "hello: %s", msg);
    ESP_LOGI(TAG, "hello: %u bytes of stack to spare, %u KB free now",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024));
    snprintf(s_hello_status, sizeof(s_hello_status), "%s", msg);
    s_hello_running = false;
    vTaskDelete(NULL);
}

/* Every minute (esp_timer task): decides whether a hello is due and, if so,
 * runs it in a short-lived task, so no stack is held between hellos. */
static void hello_tick(void *arg)
{
    (void)arg;
    if (s_hello_running || !s_url[0] || (!s_token[0] && !s_key[0])) return;
    if (!wifi_is_connected() || voip_call_active()) return;
    int64_t now = esp_timer_get_time();
    if (now < (int64_t)HELLO_BOOT_WAIT_S * 1000000 || time(NULL) < CLOCK_SET_AFTER) return;

    bool unreg = false;
    if (voip_is_enabled()) {
        for (int l = 0; l < 2; l++) if (voip_user(l)[0] && !voip_is_registered(l)) unreg = true;
    }
    if (!unreg)                  s_unreg_since_us = 0;
    else if (!s_unreg_since_us)  s_unreg_since_us = now;

    bool due = !s_hello_ok_us || now - s_hello_ok_us >= (int64_t)HELLO_EVERY_S * 1000000;
    if (s_unreg_since_us && now - s_unreg_since_us >= (int64_t)HELLO_UNREG_S * 1000000 &&
        (s_hello_ok_us < s_unreg_since_us || now - s_hello_ok_us >= (int64_t)HELLO_UNREG_GAP_S * 1000000))
        due = true;
    if (!due) return;
    /* Not while a phone is in use, even for a dial tone or a message: the handshake stops storage reads
     * for seconds at a time, which is heard as gaps. The next tick looks again. */
    if (s_line_busy && s_line_busy()) return;
    if (s_hello_try_us && s_hello_try_us != s_hello_ok_us &&
        now - s_hello_try_us < (int64_t)HELLO_RETRY_S * 1000000) return;

    s_hello_running = true;
    if (xTaskCreate(hello_task, "prov_hello", HELLO_STACK, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        s_hello_running = false;
        s_hello_try_us = now;
        ESP_LOGW(TAG, "hello: not enough memory to start; will try again");
    }
}

void voip_prov_start(void)
{
    load();
    if (s_hello_timer) return;
    const esp_timer_create_args_t args = { .callback = hello_tick, .name = "prov_hello" };
    if (esp_timer_create(&args, &s_hello_timer) == ESP_OK) {
        esp_timer_start_periodic(s_hello_timer, 60ULL * 1000000);
    }
}

/* ---- text-to-speech ---------------------------------------------------- */

#define TTS_TIMEOUT_MS  90000             /* the server may queue behind other renders */
#define TTS_MAX_BYTES   (1024 * 1024)
/* A clip comes in parts, each on a new TLS connection. The server's TLS starts
 * a connection with ~1.2 KB records and grows them by that much per record, so
 * a 24 KB part never sees a record over ~7 KB. One long download reaches 16 KB
 * records after ~90 KB, and the board rarely has a free block that large. */
#define TTS_PART_BYTES  (24 * 1024)

static volatile size_t s_dl_saved, s_dl_total;   /* the clip downloading now, for a progress bar */

void voip_prov_tts_progress(size_t *saved, size_t *total) { *saved = s_dl_saved; *total = s_dl_total; }

typedef struct {
    storage_writer_t w;
    bool began, write_fail;
    size_t total;          /* the clip's size, from its RIFF header; 0 = not known yet */
    size_t saved;
} tts_dl_t;

/* Reads up to n bytes, waiting for short reads; returns how many arrived. */
static int read_full(esp_http_client_handle_t c, char *buf, int n)
{
    int got = 0, r;
    while (got < n && (r = esp_http_client_read(c, buf + got, n - got)) > 0) got += r;
    return got;
}

/* One signed POST to /api/v1/tts. On 200 the bytes are appended to the clip in
 * storage (the first part opens it); otherwise the error reply lands in resp.
 * Returns the HTTP status, or -3 when the part didn't arrive or save whole. */
static int tts_post(const char *body, bool use_token, long offset, const char *name,
                    char *resp, size_t resp_len, tts_dl_t *dl)
{
    char auth[256];
    if (!make_auth("/api/v1/tts", body, use_token, offset, auth, sizeof(auth))) return -2;
    char url[URL_LEN + 32];
    snprintf(url, sizeof(url), "%s/api/v1/tts", s_url);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = TTS_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .buffer_size = 1024,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    mem_tls_begin();   /* a web page and this connection take turns when memory is short (aec.h) */
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Authorization", auth);
    esp_http_client_set_header(c, "Connection", "close");

    int status = -1, blen = (int)strlen(body);
    resp[0] = '\0';
    if (esp_http_client_open(c, blen) == ESP_OK && esp_http_client_write(c, body, blen) == blen) {
        int64_t len = esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status == 200) {
            char *chunk = malloc(1024);
            size_t got = 0;
            bool ok = chunk && len > 0 && (!dl->total || dl->saved + (size_t)len <= dl->total);
            if (ok && !dl->began) {
                /* The first part starts with the RIFF header, which gives the clip's
                 * size. A server without parts sends the whole clip: same header. */
                int n = read_full(c, chunk, 8);
                got = (size_t)n;
                uint32_t riff = n == 8 ? (uint8_t)chunk[4] | (uint8_t)chunk[5] << 8 |
                                         (uint8_t)chunk[6] << 16 | (uint32_t)(uint8_t)chunk[7] << 24 : 0;
                dl->total = (n == 8 && !memcmp(chunk, "RIFF", 4)) ? (size_t)riff + 8 : 0;
                if (dl->total < (size_t)len) dl->total = (size_t)len;   /* a header that undercounts */
                ok = n == 8 && dl->total > 44 && dl->total <= TTS_MAX_BYTES &&
                     storage_write_begin_local(name, dl->total, &dl->w) == ESP_OK;
                dl->began = ok;
                if (ok && storage_write_chunk(&dl->w, chunk, got) != ESP_OK) { ok = false; dl->write_fail = true; }
                else if (!ok && n == 8 && dl->total > 44 && dl->total <= TTS_MAX_BYTES) dl->write_fail = true;
                if (ok) dl->saved += got;
            }
            if (ok) {
                int n;
                while (got < (size_t)len && (n = esp_http_client_read(c, chunk, 1024)) > 0) {
                    if (storage_write_chunk(&dl->w, chunk, (size_t)n) != ESP_OK) { ok = false; dl->write_fail = true; break; }
                    got += (size_t)n;
                    dl->saved += (size_t)n;
                    s_dl_saved = dl->saved;
                    s_dl_total = dl->total;
                }
                if (got != (size_t)len) ok = false;
            }
            if (!ok) {
                /* Say which: storage full (or failing), or the download cut short, which on a
                 * board is nearly always TLS running out of memory mid-file. */
                if (!chunk)
                    snprintf(resp, resp_len, "{\"message\":\"Not enough memory to start the download\"}");
                else if (dl->write_fail)
                    snprintf(resp, resp_len, "{\"message\":\"Couldn't write the audio to storage "
                             "(%u of %u bytes): it may be full. A microSD card adds room\"}",
                             (unsigned)dl->saved, (unsigned)dl->total);
                else
                    snprintf(resp, resp_len, "{\"message\":\"The download stopped partway (%u of %u "
                             "bytes): the board ran short of memory\"}", (unsigned)dl->saved,
                             (unsigned)(dl->total ? dl->total : (size_t)len));
                status = -3;
            }
            free(chunk);
        } else {
            int got = read_full(c, resp, (int)resp_len - 1);
            resp[got] = '\0';
        }
    }
    esp_http_client_cleanup(c);
    mem_tls_end();
    return status;
}

static char *tts_body(const char *text, size_t start)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) return NULL;
    cJSON_AddStringToObject(j, "text", text);
    char lang[8];
    board_language_get(lang, sizeof(lang));
    if (strcmp(lang, "en") != 0) cJSON_AddStringToObject(j, "lang", lang);
    cJSON_AddNumberToObject(j, "start", (double)start);
    cJSON_AddNumberToObject(j, "length", TTS_PART_BYTES);
    char *body = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    return body;
}

esp_err_t voip_prov_tts_probe(char *msg, size_t msg_len)
{
    s_offset_at_us = 0;   /* ask /api/v1/info again: the server's voice may have changed */
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    finish(resp);
    return ESP_OK;
}

esp_err_t voip_prov_tts(const char *text, const char *name, char *msg, size_t msg_len)
{
    if (!text || !text[0]) { snprintf(msg, msg_len, "Type the text to speak first"); return ESP_ERR_INVALID_ARG; }
    long offset;
    char *resp = begin(&offset, msg, msg_len);
    if (!resp) return ESP_FAIL;
    if (s_tts == 0) {
        snprintf(msg, msg_len, "This provisioner doesn't offer text-to-speech");
        finish(resp);
        return ESP_ERR_NOT_SUPPORTED;
    }

    tts_dl_t dl = { 0 };
    s_dl_saved = s_dl_total = 0;
    bool use_token = true;
    int st = 200, parts = 0;
    while (st == 200 && (!dl.began || dl.saved < dl.total)) {
        char *body = tts_body(text, dl.saved);
        if (!body) { st = -1; snprintf(resp, RESP_MAX, "{\"message\":\"Out of memory\"}"); break; }
        st = tts_post(body, use_token, offset, name, resp, RESP_MAX, &dl);
        if (st == 401 && use_token && !dl.began && s_token[0] && s_key[0] && is_auth_rejection(resp)) {
            use_token = false;
            st = tts_post(body, false, offset, name, resp, RESP_MAX, &dl);
        }
        free(body);
        parts++;
    }
    esp_err_t err = ESP_FAIL;
    if (st == 200 && storage_write_end(&dl.w) != ESP_OK) {
        st = -3;
        snprintf(resp, RESP_MAX, "{\"message\":\"Couldn't finish saving the audio: storage may be full. "
                 "A microSD card adds room\"}");
        dl.began = false;   /* end already closed it */
    }
    if (st == 200) {
        snprintf(msg, msg_len, "Made on the server and saved (%u KB)", (unsigned)((dl.saved + 512) / 1024));
        err = ESP_OK;
    } else {
        if (dl.began) storage_write_abort(&dl.w);
        server_message(resp, st < 0 && resp[0] ? 500 : st, msg, msg_len);
    }
    ESP_LOGI(TAG, "tts '%s': %s (%d part%s)", name, msg, parts, parts == 1 ? "" : "s");
    finish(resp);
    return err;
}
