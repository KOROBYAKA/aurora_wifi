#include "config.h"
#include "ptp_codec.h"

//Initialize network configuration
const net_conf net_config = {
    .server_ip = "", // Set to the measurement server's IPv4 address.
    .server_port = 8080,
    .local_port = 5050,
    .ptp_port = PTP_EVENT_PORT,
    .sta_tag = 0,
};

//Wi-Fi configuration for station mode
wifi_config_t sta_cfg = {
.sta = {
    .ssid = "AURORA",
    //.password = "password",
    .scan_method = WIFI_FAST_SCAN,
    //.threshold.authmode = WIFI_AUTH_WPA2_PSK,
}
};