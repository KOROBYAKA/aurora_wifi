#pragma once

#include <stdbool.h>
#include <stdint.h>

bool wifi_init_sta(void);

// On success, writes the station IPv4 address in network byte order.
bool wifi_sta_ipv4(uint32_t *ipv4);

int init_udp_socket(unsigned int sock_num);
