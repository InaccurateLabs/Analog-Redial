idf_component_register(
    SRCS "telephony.c" "pt_escape.c"
    INCLUDE_DIRS "include"
    REQUIRES dialplan ag1170 audio dtmf tones voip player recorder storage board activity esp_timer esp_app_format bt_companion auxpins webhook callcap homecall payphone weather timeclock phrases hunt wifi
)
