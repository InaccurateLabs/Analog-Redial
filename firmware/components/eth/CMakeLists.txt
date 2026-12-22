idf_component_register(
    SRCS "eth.c"
    INCLUDE_DIRS "include"
    REQUIRES board
    PRIV_REQUIRES esp_eth esp_netif esp_event esp_hw_support driver sdcard wifi sdmmc
)
