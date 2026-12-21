#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool wifi_init_sta(void);

// On success, writes the station IPv4 address in network byte order.
bool wifi_sta_ipv4(uint32_t *ipv4);

int init_udp_socket(unsigned int sock_num);

/* Single UDP submission to a host-order endpoint, before a monotonic deadline. */
bool udp_submit_before(int socket_fd, uint32_t ipv4, uint16_t port, const uint8_t *data,
                       size_t size, uint64_t deadline_ns);
