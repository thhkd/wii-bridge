idf_component_register(SRCS "bridge.c" "hid.c" "sdp.c" "network.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_driver_uart esp_driver_gpio esp_timer
                                     esp_wifi esp_event esp_netif esp_http_server
                                     app_update esp_app_format esp_hw_support json
                       EMBED_TXTFILES "index.html")
