idf_component_register(
    SRCS "board.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_timer nvs_flash esp_hw_support hal led_strip esp_app_format
    PRIV_REQUIRES esp_system riscv
)
# The crash note: our handler runs first, then the system's own (board.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")

