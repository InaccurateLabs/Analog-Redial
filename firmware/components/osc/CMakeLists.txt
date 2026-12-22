idf_component_register(
    SRCS "osc.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash lwip esp_timer board telephony dialplan auxpins activity webhook wifi
)
