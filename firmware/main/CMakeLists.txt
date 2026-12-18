idf_component_register(SRCS "main.c" "config.c" "netwroking.c"
                            "ptp.c" "ptp_codec.c" "ptp_exchange.c" "ptp_clock.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_event esp_netif esp_wifi esp_timer lwip nvs_flash)
