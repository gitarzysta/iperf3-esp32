idf_component_register(SRCS "main.c" "settings.c" "wifi.c" "setup.c"
                       EMBED_TXTFILES "setup.html"
                       PRIV_REQUIRES iperf3_client console esp_wifi esp_netif nvs_flash esp_event
                                     esp_system esp_http_server esp_timer esp_driver_gpio json)
