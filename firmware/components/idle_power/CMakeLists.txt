idf_component_register(
    SRCS "idle_power.c"
    INCLUDE_DIRS "include"
    REQUIRES board es8388 ag1170 audio telephony storage voip wifi nvs_flash esp_timer esp_pm esp_hw_support
)
