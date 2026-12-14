idf_component_register(
    SRCS "osc_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash lwip esp_timer board webhook ag1170 audio player auxpins wifi
)
