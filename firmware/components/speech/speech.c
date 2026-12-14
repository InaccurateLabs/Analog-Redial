#include "speech.h"
#include "voip_prov.h"
#include "storage.h"
#include "activity.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "speech";

static portMUX_TYPE    s_lock = portMUX_INITIALIZER_UNLOCKED;
static speech_status_t s_st;
static speech_item_fn  s_get;
static void           *s_ctx;

bool speech_available(char *msg, size_t msg_len)
{
    const char *why = NULL;
    if (!voip_prov_url()[0] || !(voip_prov_has_key() || voip_prov_enrolled()))
        why = "Making speech needs the VoIP provisioner with text-to-speech: set it up on the VOIP tab.";
    else if (voip_prov_tts_state() == 0)
        why = "The VoIP provisioner this board uses doesn't offer text-to-speech (install it with install.sh --with-tts).";
    if (msg && msg_len) snprintf(msg, msg_len, "%s", why ? why : "");
    return why == NULL;
}

bool speech_is_current(const char *name, const char *text)
{
    const char *voice = voip_prov_tts_voice();
    if (!voice[0]) return false;
    char want[96];
    voip_prov_tts_tag(voice, text, want, sizeof(want));
    storage_reader_t r;
    if (storage_read_open(name, &r) != ESP_OK) return false;
    char head[384];
    size_t n = storage_read_chunk(&r, head, sizeof(head));
    storage_read_close(&r);
    size_t wl = strlen(want);
    for (size_t i = 0; i + wl < n; i++)
        if (memcmp(head + i, want, wl) == 0 && head[i + wl] == '\0') return true;
    return false;
}

static void set_error(const char *fmt, const char *a, const char *b)
{
    portENTER_CRITICAL(&s_lock);
    snprintf(s_st.error, sizeof(s_st.error), fmt, a, b);
    portEXIT_CRITICAL(&s_lock);
}

static void speech_task(void *arg)
{
    (void)arg;
    char msg[VOIP_PROV_MSG_LEN];
    char name[SPEECH_NAME_MAX];
    char *text = malloc(SPEECH_TEXT_MAX);   /* only while speech is being made (it was a static ~480 bytes) */
    /* Learns the server's voice (and that it offers TTS at all). */
    bool ok = text && voip_prov_refresh(msg, sizeof(msg)) == ESP_OK && voip_prov_tts_state() == 1 &&
              voip_prov_tts_voice()[0];
    if (!text) {
        set_error("%s%s", "Out of memory", "");
    } else if (!ok) {
        set_error("%s%s", voip_prov_tts_state() == 0 ? "This provisioner doesn't offer text-to-speech"
                          : voip_prov_tts_state() == 1 ? "The server's text-to-speech is too old: re-run its install.sh --with-tts"
                          : msg, "");
    }
    int in_a_row = 0;
    for (int i = 0; ok && i < s_st.total; i++) {
        bool have = s_get(i, name, sizeof(name), text, SPEECH_TEXT_MAX, s_ctx) && name[0] && text[0];
        if (!have) {
            portENTER_CRITICAL(&s_lock); s_st.skipped++; s_st.done++; portEXIT_CRITICAL(&s_lock);
            continue;
        }
        if (speech_is_current(name, text)) {
            portENTER_CRITICAL(&s_lock); s_st.skipped++; portEXIT_CRITICAL(&s_lock);
        } else if (voip_prov_tts(text, name, msg, sizeof(msg)) == ESP_OK) {
            portENTER_CRITICAL(&s_lock); s_st.made++; portEXIT_CRITICAL(&s_lock);
            in_a_row = 0;
        } else {
            portENTER_CRITICAL(&s_lock); s_st.failed++; portEXIT_CRITICAL(&s_lock);
            set_error("%s: %s", name, msg);
            if (++in_a_row >= 3) {   /* the server is down or over quota: stop */
                ESP_LOGW(TAG, "%s: three failures in a row, stopping", s_st.what);
                break;
            }
        }
        portENTER_CRITICAL(&s_lock); s_st.done++; portEXIT_CRITICAL(&s_lock);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    activity_log("Spoken audio for %s: %d made, %d already current, %d failed",
                 s_st.what, s_st.made, s_st.skipped, s_st.failed);
    portENTER_CRITICAL(&s_lock);
    s_st.running = false;
    portEXIT_CRITICAL(&s_lock);
    free(text);
    vTaskDelete(NULL);
}

esp_err_t speech_start(const char *what, int count, speech_item_fn get, void *ctx)
{
    if (count <= 0 || !get) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    if (s_st.running) { portEXIT_CRITICAL(&s_lock); return ESP_ERR_INVALID_STATE; }
    memset(&s_st, 0, sizeof(s_st));
    s_st.running = true;
    s_st.total = count;
    snprintf(s_st.what, sizeof(s_st.what), "%s", what);
    s_get = get;
    s_ctx = ctx;
    portEXIT_CRITICAL(&s_lock);
    if (xTaskCreate(speech_task, "speech", 8192, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_lock);
        s_st.running = false;
        snprintf(s_st.error, sizeof(s_st.error), "Out of memory");
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void speech_status(speech_status_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_lock);
}
