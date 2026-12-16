idf_component_register(
    SRCS "voip.c" "rtp.c" "rtp_event.c" "sip_util.c" "jitbuf.c"
    INCLUDE_DIRS "include"
    REQUIRES audio audio_convert dtmf tones aec wifi board mbedtls nvs_flash mdns lwip esp_netif esp_wifi esp_timer esp_hw_support
)
