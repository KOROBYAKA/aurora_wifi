#ifndef PTP_EXCHANGE_H
#define PTP_EXCHANGE_H

#include <stdbool.h>
#include <stdint.h>

#include "ptp_codec.h"

typedef struct {
    bool valid;
    uint16_t sequence_id;
    ptp_port_identity_t source;
    uint32_t source_ip;
    int64_t received_us;
    int64_t t1_ns;
    int64_t sync_correction;
    int64_t follow_up_correction;
} ptp_sync_pair_t;

typedef struct {
    bool active;
    bool sent;
    uint16_t sequence_id;
    int64_t begun_us;
    int64_t sent_us;
    ptp_sync_pair_t sync;
} ptp_pending_exchange_t;

/* Zero-initialize before use. Local times are from one monotonic clock. */
typedef struct {
    ptp_sync_pair_t latest_sync;
    ptp_pending_exchange_t pending_exchange;
    ptp_sync_pair_t awaiting_follow_up;
} ptp_exchange_t;

typedef struct {
    int64_t offset_ns;
    int64_t delay_ns;
    uint16_t sequence_id;
} ptp_sample_t;

/* A Follow_Up must match an already observed Sync. IPv4 values are compared as supplied. */
void ptp_observe_sync(ptp_exchange_t *state, const ptp_message_t *message,
                      uint32_t source_ip, int64_t received_us);
/* Consumes the latest pair (less than 3 s old) and starts a 2 s deadline. */
bool ptp_exchange_begin(ptp_exchange_t *state, int64_t now_us,
                        uint16_t request_sequence);
void ptp_exchange_sent(ptp_exchange_t *state, int64_t sent_us);
void ptp_exchange_cancel(ptp_exchange_t *state);
bool ptp_exchange_expire(ptp_exchange_t *state, int64_t now_us);
/* On success, returns master-minus-local offset and one-way delay, both in ns. */
bool ptp_exchange_response(ptp_exchange_t *state, const ptp_message_t *message,
                           uint32_t source_ip, const ptp_port_identity_t *local,
                           int64_t now_us, ptp_sample_t *sample);

#endif
