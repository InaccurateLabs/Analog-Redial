#pragma once
#include "esp_err.h"
static inline esp_err_t esp_register_shutdown_handler(void (*f)(void)) { (void)f; return ESP_OK; }
