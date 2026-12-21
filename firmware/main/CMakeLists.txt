idf_component_register(SRCS "main.c" "config.c" "netwroking.c"
                            "ptp.c" "ptp_codec.c" "ptp_exchange.c" "ptp_clock.c"
                            "test_generator.c" "test_data_run.c" "protocol_adapter.c"
                            "../../protocol/client.c" "../../protocol/protocol.c"
                       INCLUDE_DIRS "." "../../protocol"
                       PRIV_REQUIRES esp_event esp_netif esp_wifi esp_timer lwip nvs_flash)
