idf_component_register(
    SRCS "localcall.c" "localcall_check.c"
    INCLUDE_DIRS "include"
    REQUIRES mdns nvs_flash esp_timer lwip dialplan
)
