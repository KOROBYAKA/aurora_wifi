#ifndef MEASUREMENT_SERVER_H
#define MEASUREMENT_SERVER_H

#include "protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SERVER_DEFAULT_START_DELAY_MS UINT32_C(2000)
#define SERVER_DEFAULT_RX_GRACE_NS UINT64_C(2000000000)
#define SERVER_DEFAULT_START_RETRY_INTERVAL_MS UINT32_C(50)
#define SERVER_DEFAULT_START_RETRY_SAFETY_MS UINT32_C(50)

typedef enum {
    SERVER_OK,
    SERVER_FATAL
} server_status_t;

typedef enum {
    SERVER_WAITING_FOR_ALL_STA,
    SERVER_ARMED,
    SERVER_RUNNING,
    SERVER_FINISHED
} server_state_t;

typedef struct {
    size_t expected_sta_count;
    uint32_t start_delay_ms;
    uint16_t duration_s;
    uint16_t packet_rate_hz;
    uint16_t packet_size_bytes;
    uint64_t rx_grace_ns;
    /* Interval between round-robin START_TEST unicast retries, in ms. Zero
     * selects SERVER_DEFAULT_START_RETRY_INTERVAL_MS. */
    uint32_t start_retry_interval_ms;
    /* Stop retrying when the remaining delay to the absolute start deadline
     * drops below this many ms; those STAs are marked as not acked. Zero
     * selects SERVER_DEFAULT_START_RETRY_SAFETY_MS. */
    uint32_t start_retry_safety_ms;
} server_config_t;

typedef struct {
    uint32_t ipv4; /* Host-order number, e.g. 0xC0000201 for 192.0.2.1. */
    uint16_t port; /* Host order. */
} server_endpoint_t;

typedef struct {
    server_endpoint_t endpoint;
    bool registered;
    bool start_acked; /* Independent acceptance confirmation; no retry is used. */
    uint64_t received_count;
    bool has_report;
    protocol_test_done_t report;
} server_sta_t;

typedef enum {
    SERVER_TIMER_START,
    SERVER_TIMER_RX_CUTOFF,
    SERVER_TIMER_START_RETRY
} server_timer_t;

typedef enum {
    SERVER_EVENT_RX_MESSAGE,
    SERVER_EVENT_START_TIME_REACHED,
    SERVER_EVENT_RX_CUTOFF,
    SERVER_EVENT_START_RETRY_TICK
} server_event_type_t;

typedef struct {
    server_event_type_t type;
    struct {
        protocol_message_t message;
        server_endpoint_t source;
        /* Actual UDP payload length for TEST_DATA. */
        size_t payload_size;
    } rx;
} server_event_t;

/*
 * All callbacks are required, run on the single owner, and must not re-enter
 * the FSM. Copy any borrowed callback data needed after return. Unicast ACKs
 * use the server's port (8080). The broadcast callback submits one encoded
 * datagram to the configured directed-broadcast IPv4 and the given UDP port.
 */
typedef struct {
    void *context;
    bool (*send_unicast)(void *context, server_endpoint_t destination,
                         const uint8_t *bytes, size_t size);
    bool (*send_broadcast)(void *context, uint16_t destination_port,
                           const uint8_t *bytes, size_t size);
    uint64_t (*monotonic_now_ns)(void *context);
    /* Arm or replace the one-shot timer of this kind at a monotonic deadline. */
    bool (*timer_arm)(void *context, server_timer_t timer, uint64_t deadline_ns);
    /* Cancellation must also be safe when the timer is inactive. */
    void (*timer_cancel)(void *context, server_timer_t timer);
    /* Called once after cutoff, with both complete and incomplete STA results. */
    void (*experiment_finished)(void *context, const server_sta_t *stations,
                                size_t count);
} server_ops_t;

/* Storage is public for static allocation; only the FSM mutates it. */
typedef struct {
    server_ops_t ops;
    server_config_t config;
    server_state_t state;
    server_sta_t *stations;
    size_t sta_count;
    uint64_t broadcast_monotonic_ns;
    uint64_t start_deadline_ns;
    uint64_t test_end_deadline_ns;
    uint64_t rx_cutoff_deadline_ns;
    uint8_t start_message[PROTOCOL_START_TEST_SIZE];
    /* Round-robin cursor into stations[] for START_TEST unicast retries. */
    size_t start_retry_cursor;
} server_t;

/* Set default timing; caller must fill in STA count and test parameters. */
server_config_t server_default_config(void);

/*
 * The caller supplies storage for at least expected_sta_count entries and keeps
 * it alive throughout the experiment. After SERVER_FATAL, stop dispatching and
 * let the adapter clean up before manually calling server_init again.
 */
server_status_t server_init(server_t *server, const server_ops_t *ops,
                            const server_config_t *config, server_sta_t *stations,
                            size_t capacity);

/* RX events carry decoded messages. TEST_DATA counts from broadcast until the
 * RX cutoff, since relative scheduling may let valid data arrive before the
 * nominal start.
 */
server_status_t server_handle_event(server_t *server, const server_event_t *event);
server_state_t server_get_state(const server_t *server);
const server_sta_t *server_get_stations(const server_t *server, size_t *count);

#ifdef __cplusplus
}
#endif

#endif
