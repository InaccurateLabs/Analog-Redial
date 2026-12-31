if(CONFIG_BOARD_TYPE_SMD2 OR CONFIG_BOARD_TYPE_SMD4 OR CONFIG_BOARD_TYPE_SMD5 OR CONFIG_BOARD_TYPE_SMD6 OR CONFIG_BOARD_TYPE_SMD7)
    set(srcs "es8388.c")
else()
    set(srcs "")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES board driver
)
