idf_component_register(
    SRCS "hunt.c"
    INCLUDE_DIRS "include"
    REQUIRES dialplan storage speech homecall activity nvs_flash esp_http_client esp_timer esp_hw_support freertos
)
