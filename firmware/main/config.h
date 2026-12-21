#include "esp_wifi.h"
#include <stdint.h> 

typedef struct net_conf{
    const char *server_ip;
    uint16_t server_port;
    uint16_t local_port;
    uint16_t ptp_port;
    uint8_t sta_tag;
}net_conf;

extern const net_conf net_config;
extern wifi_config_t sta_cfg;

