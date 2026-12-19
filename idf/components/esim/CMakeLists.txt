idf_component_register(
    SRCS "src/esim.c" "src/esim_codec.c" "src/esim_switch.c"
    INCLUDE_DIRS "include"
    REQUIRES core modem esp_timer
)
