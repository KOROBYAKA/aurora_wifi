#ifndef MEASUREMENT_PROTOCOL_H
#define MEASUREMENT_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PROTOCOL_VERSION = 3, /* Wire timestamps use TSF microseconds. */
    PROTOCOL_SERVER_PORT = 8080,
    PROTOCOL_STA_PORT = 5050,
    PROTOCOL_HEADER_SIZE = 2,
    PROTOCOL_ACK_SIZE = 3,
    PROTOCOL_START_TEST_SIZE = 16,
    PROTOCOL_TEST_DATA_HEADER_SIZE = 17,
    PROTOCOL_TEST_DONE_SIZE = 18,
    PROTOCOL_MAX_UDP_PAYLOAD = 65507
};

typedef enum {
    PROTOCOL_REG_REQ = 0x01,
    PROTOCOL_ACK = 0x02,
    /* 0x03 and 0x04 are reserved. */
    PROTOCOL_START_TEST = 0x06,
    PROTOCOL_TEST_DATA = 0x08,
    PROTOCOL_TEST_DONE = 0x09,
    PROTOCOL_REINIT = 0x0C
} protocol_message_type_t;

/* The association's TSF paired with the same clock used for monotonic deadlines. */
typedef struct {
    uint64_t tsf_us;
    uint64_t monotonic_ns;
} protocol_clock_sample_t;

typedef struct {
    uint64_t start_tsf_us;
    uint16_t duration_s;
    uint16_t packet_rate_hz;
    uint16_t packet_size_bytes;
} protocol_start_test_t;

typedef struct {
    uint16_t length; /* Zero padding bytes, excluding the fixed header. */
    uint32_t seq_id;
    uint64_t tx_tsf_us;
    uint8_t sta_tag; /* Measurement metadata, not station identity. */
} protocol_test_data_t;

typedef struct {
    uint64_t generated;
    uint64_t submitted;
} protocol_test_done_t;

typedef struct {
    protocol_message_type_t type;
    union {
        protocol_message_type_t acked_type;
        protocol_start_test_t start_test;
        protocol_test_data_t test_data;
        protocol_test_done_t test_done;
    } body;
} protocol_message_t;

/* Validates wire field ranges, not the clock or platform limits. */
bool protocol_start_test_valid(const protocol_start_test_t *config);

/* Returns the encoded length, or zero for an invalid message or short buffer. */
size_t protocol_encode(const protocol_message_t *message, uint8_t *buffer,
                       size_t capacity);

/* Pass one complete datagram. The adapter must discard socket-truncated input. */
bool protocol_decode(const uint8_t *buffer, size_t length,
                     protocol_message_t *message);

#ifdef __cplusplus
}
#endif

#endif
