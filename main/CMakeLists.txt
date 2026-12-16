idf_component_register(SRCS "bridge.c" "hid.c" "sdp.c" INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_driver_uart esp_timer)
