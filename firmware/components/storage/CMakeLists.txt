idf_component_register(
    SRCS "storage.c" "flashbench.c"
    INCLUDE_DIRS "include"
    REQUIRES spiffs sdcard spi_flash esp_partition app_update esp_timer
)
