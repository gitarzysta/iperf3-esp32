idf_component_register(SRCS "iperf3_client.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_timer lwip
                       PRIV_REQUIRES json heap)
