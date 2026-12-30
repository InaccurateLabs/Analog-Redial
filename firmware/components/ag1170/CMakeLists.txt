idf_component_register(
    SRCS "ag1170.c" "line_expander.c" "pulse_test.c"
    INCLUDE_DIRS "include"
    REQUIRES board driver esp_timer
)
