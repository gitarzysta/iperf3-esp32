idf_component_register(SRCS "main.c" "settings.c" "slots.c"
                       PRIV_REQUIRES iperf3_client console esp_wifi esp_netif nvs_flash esp_event
                                     esp_system wifi_setup app_update esp_partition)
