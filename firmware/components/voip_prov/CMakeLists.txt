idf_component_register(
    SRCS "voip_prov.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client mbedtls json nvs_flash mdns esp_hw_support esp_timer freertos board voip storage wifi aec esp_app_format
)
