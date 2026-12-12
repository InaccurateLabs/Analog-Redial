idf_component_register(
    SRCS "speech.c"
    INCLUDE_DIRS "include"
    REQUIRES voip_prov storage activity freertos
)
