idf_component_register(
    SRCS "phrases.c"
    INCLUDE_DIRS "include"
    REQUIRES dialplan storage speech nvs_flash esp_hw_support freertos
)
