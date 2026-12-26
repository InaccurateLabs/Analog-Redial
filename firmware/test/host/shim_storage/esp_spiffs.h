#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
typedef struct { const char *base_path, *partition_label; size_t max_files; bool format_if_mount_failed; } esp_vfs_spiffs_conf_t;
static inline esp_err_t esp_vfs_spiffs_register(const esp_vfs_spiffs_conf_t *c) { (void)c; return ESP_OK; }
static inline esp_err_t esp_vfs_spiffs_unregister(const char *l) { (void)l; return ESP_OK; }
static inline esp_err_t esp_spiffs_info(const char *l, size_t *t, size_t *u) { (void)l; *t = 1000000; *u = 0; return ESP_OK; }
static inline esp_err_t esp_spiffs_format(const char *l) { (void)l; return ESP_OK; }
/* A stand-in cleaner: each call that wants more clean space than there is cleans one step's worth. */
static size_t shim_clean, shim_dirty; static int shim_gc_runs;
static inline esp_err_t esp_spiffs_gc(const char *l, size_t n)
{
    (void)l;
    while (n > shim_clean) {
        if (shim_dirty < 2048) return ESP_FAIL;
        shim_dirty -= 2048; shim_clean += 2048; shim_gc_runs++;
    }
    return ESP_OK;
}
