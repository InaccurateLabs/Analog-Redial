idf_component_register(
    SRCS "logbuf.c"
    INCLUDE_DIRS "include"
    REQUIRES log driver esp_timer heap
)
