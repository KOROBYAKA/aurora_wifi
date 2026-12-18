#ifndef PTP_CODEC_H
#define PTP_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    PTP_DOMAIN = 0,
    PTP_EVENT_PORT = 319,
    PTP_GENERAL_PORT = 320,
    PTP_DELAY_REQ_SIZE = 44,
};

#define PTP_MULTICAST_ADDR "224.0.1.129"

typedef struct {
    uint8_t clock_id[8];
    uint16_t port_number;
} ptp_port_identity_t;

typedef enum {
    PTP_SYNC = 0,
    PTP_FOLLOW_UP = 8,
    PTP_DELAY_RESP = 9,
} ptp_message_type_t;

typedef struct {
    ptp_message_type_t type;
    uint16_t sequence_id;
    ptp_port_identity_t source;
    int64_t correction_scaled_ns;  // Wire correction in units of 2^-16 ns.
    int64_t timestamp_ns;          // Zero for two-step Sync; no correction applied.
    ptp_port_identity_t requesting_port;  // Populated only for Delay_Resp.
} ptp_message_t;

// Decode a default-profile PTPv2 datagram. Trailing TLVs are checked for
// framing only and ignored. On failure, *out is unchanged.
bool ptp_decode(const uint8_t *bytes, size_t size, uint8_t domain, ptp_message_t *out);

// Return PTP_DELAY_REQ_SIZE on success, or zero without writing on failure.
size_t ptp_encode_delay_req(uint8_t *bytes, size_t capacity, uint8_t domain,
                            const ptp_port_identity_t *source, uint16_t sequence_id);

bool ptp_port_equal(const ptp_port_identity_t *a, const ptp_port_identity_t *b);

#endif
