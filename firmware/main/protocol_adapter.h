#ifndef AURORA_PROTOCOL_ADAPTER_H
#define AURORA_PROTOCOL_ADAPTER_H

#include <stdint.h>
#include "esp_err.h"

/* Start once, after initializing Wi-Fi, PTP, and the test generator. */
esp_err_t protocol_adapter_start(const char *server_ip, uint8_t sta_tag);

#endif
