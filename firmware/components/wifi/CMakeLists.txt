idf_component_register(
    SRCS "wifi.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_eth esp_netif esp_event nvs_flash board lwip esp_hw_support driver sdcard ag1170
)
