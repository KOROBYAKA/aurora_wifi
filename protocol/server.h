#ifndef MEASUREMENT_SERVER_H
#define MEASUREMENT_SERVER_H

#include "protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SERVER_DEFAULT_START_LEAD_NS UINT64_C(5000000000)
#define SERVER_DEFAULT_RX_GRACE_NS UINT64_C(2000000000)

typedef enum {
    SERVER_OK,
    SERVER_FATAL
} server_status_t;

typedef enum {
    SERVER_WAITING_FOR_ALL_STA,
    SERVER_WAITING_FOR_SYNC,
    SERVER_CONFIGURING,
    SERVER_ARMED,
    SERVER_RUNNING,
    SERVER_FINISHED
} server_state_t;

typedef struct {
    size_t expected_sta_count;
    uint16_t duration_s;
    uint16_t packet_rate_hz;
    uint16_t packet_size_bytes;
    uint64_t start_lead_ns; /* Must be positive. */
    uint64_t rx_grace_ns;
    uint64_t ptp_sync_interval_ns; /* Zero disables periodic resynchronization. */
} server_config_t;

typedef struct {
    uint32_t ipv4; /* Host-order number, e.g. 0xC0000201 for 192.0.2.1. */
    uint16_t port; /* Host order. */
} server_endpoint_t;

typedef struct {

    server_endpoint_t endpoint;
    bool registered;
    bool synchronized;
    bool start_acked;
    bool start_pending;
    uint64_t retry_deadline_ns;
    bool has_report;
    protocol_test_done_t report;
} server_sta_t;

typedef struct {
    uint32_t src_ipv4; /* Host order. */
    uint8_t sta_tag;
    uint32_t seq_id;
    int64_t tx_timestamp_ns;
    int64_t rx_timestamp_ns;
    uint16_t packet_size_bytes;
} server_measurement_t;

typedef enum {
    SERVER_TIMER_RETRY,
    SERVER_TIMER_START,
    SERVER_TIMER_RX_CUTOFF,
    SERVER_TIMER_PTP_SYNC
} server_timer_t;

typedef enum {
    SERVER_EVENT_RX_MESSAGE,
    SERVER_EVENT_RETRY_TIMEOUT,
    SERVER_EVENT_START_TIME_REACHED,
    SERVER_EVENT_RX_CUTOFF,
    SERVER_EVENT_PTP_SYNC
} server_event_type_t;

typedef struct {
    server_event_type_t type;
    struct {
        protocol_message_t message;
        server_endpoint_t source;
        /* Actual UDP payload length and kernel realtime timestamp for TEST_DATA. */
        size_t payload_size;
        int64_t rx_timestamp_ns;
    } rx;
} server_event_t;

/*
 * All callbacks are required, run on the single owner, and must not re-enter
 * the FSM. Copy any borrowed callback data needed after return. Both send
 * callbacks use the adapter's server port (8080) and report local submission.
 */
typedef struct {
    void *context;
    bool (*send_unicast)(void *context, server_endpoint_t destination,
                         const uint8_t *bytes, size_t size);
    bool (*send_broadcast)(void *context, uint16_t destination_port,
                           const uint8_t *bytes, size_t size);
    uint64_t (*monotonic_now_ns)(void *context);
    bool (*realtime_now_ns)(void *context, int64_t *now_ns);
    /* Arm or replace the one-shot timer of this kind at a monotonic deadline. */
    bool (*timer_arm)(void *context, server_timer_t timer, uint64_t deadline_ns);
    /* Cancellation must also be safe when the timer is inactive. */
    void (*timer_cancel)(void *context, server_timer_t timer);
    void (*submit_measurement)(void *context, const server_measurement_t *measurement);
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
    int64_t start_time_ns;
    int64_t rx_cutoff_time_ns;
    uint64_t start_deadline_ns;
    uint64_t test_end_deadline_ns;
    uint64_t rx_cutoff_deadline_ns;
    uint64_t ptp_sync_deadline_ns;
    size_t next_ptp_sync_sta;
    bool ptp_sync_timer_active;
    uint8_t start_message[PROTOCOL_START_TEST_SIZE];
} server_t;

/* Set the default timing; the caller must fill in the STA count and test parameters. */
server_config_t server_default_config(void);

/*
 * The caller supplies storage for at least expected_sta_count entries and keeps
 * it alive throughout the experiment. After SERVER_FATAL, stop dispatching and
 * let the adapter clean up before manually calling server_init again.
 */
server_status_t server_init(server_t *server, const server_ops_t *ops,
                            const server_config_t *config, server_sta_t *stations,
                            size_t capacity);
/* RX events carry decoded messages. Dispatch stops accepting data at monotonic cutoff,
 * and each accepted record's realtime RX timestamp must be inside the receive window.
 */
server_status_t server_handle_event(server_t *server, const server_event_t *event);
server_state_t server_get_state(const server_t *server);
const server_sta_t *server_get_stations(const server_t *server, size_t *count);

#ifdef __cplusplus
}
#endif

#endif
