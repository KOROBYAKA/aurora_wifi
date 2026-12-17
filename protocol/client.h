#ifndef MEASUREMENT_CLIENT_H
#define MEASUREMENT_CLIENT_H

#include "protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLIENT_OK,
    CLIENT_FATAL
} client_status_t;

typedef enum {
    CLIENT_PROTOCOL_IDLE,
    CLIENT_PROTOCOL_REGISTERING,
    CLIENT_PROTOCOL_SYNCHRONIZING,
    CLIENT_PROTOCOL_READY,
    CLIENT_PROTOCOL_ARMED,
    CLIENT_PROTOCOL_RUNNING,
    CLIENT_PROTOCOL_FINISHED
} client_protocol_state_t;

typedef enum {
    CLIENT_TIMER_RETRY,
    CLIENT_TIMER_START,
    CLIENT_TIMER_END
} client_timer_t;

typedef struct {
    uint32_t ipv4; /* Host-order number, e.g. 0xC0000201 for 192.0.2.1. */
    uint16_t port; /* Host order. */
} client_endpoint_t;

typedef enum {
    CLIENT_EVENT_NETWORK_READY,
    CLIENT_EVENT_RX_MESSAGE,
    CLIENT_EVENT_PTP_READY,
    CLIENT_EVENT_RETRY_TIMEOUT,
    CLIENT_EVENT_START_TIME_REACHED,
    CLIENT_EVENT_TEST_TIMEOUT,
    CLIENT_EVENT_GENERATOR_DONE
} client_event_type_t;

typedef struct {
    client_event_type_t type;
    union {
        struct {
            protocol_message_t message;
            client_endpoint_t source;
        } rx;
        protocol_test_done_t final_counters;
    } data;
} client_event_t;

typedef enum {
    CLIENT_CONFIGURED,
    CLIENT_CONFIG_UNSUPPORTED, /* Platform limits reject the request; nothing prepared. */
    CLIENT_CONFIG_FAILED      /* Local preparation failed; firmware must tear down. */
} client_configure_result_t;

/*
 * All callbacks except ptp_resync are required. No callback may dispatch events recursively.
 * Ordinary requests return promptly; true means local acceptance, not completion.
 * Buffers and config pointers are borrowed until return; copy them if needed later.
 */
typedef struct {
    void *context;
    bool (*network_init)(void *context); /* Followed by NETWORK_READY. */
    bool (*send_control)(void *context, client_endpoint_t server,
                         const uint8_t *bytes, size_t size);
    bool (*ptp_start)(void *context); /* Followed by PTP_READY. */
    void (*ptp_resync)(void *context); /* Optional asynchronous resynchronization request. */
    uint64_t (*monotonic_now_ns)(void *context);
    bool (*synchronized_now_ns)(void *context, int64_t *now_ns);
    /* Arm or replace the one-shot timer for this kind. */
    bool (*timer_arm)(void *context, client_timer_t timer, uint64_t deadline_ns);
    void (*timer_cancel)(void *context, client_timer_t timer);
    client_configure_result_t (*generator_configure)(
        void *context, const protocol_start_test_t *config);
    /* The generator independently enforces the original monotonic end deadline. */
    bool (*generator_start)(void *context, const protocol_start_test_t *config,
                            uint64_t end_deadline_ns);
    /* Also works when never started or already stopped; followed by GENERATOR_DONE. */
    bool (*generator_stop)(void *context);
    /* Serialized cleanup: quiesce services, timers and queued events before returning true. */
    bool (*reset_services)(void *context);
} client_ops_t;

/* Storage is public for static allocation; only the FSM mutates it. */
typedef enum {
    CLIENT_IDLE,
    CLIENT_WAIT_REG_ACK,
    CLIENT_WAIT_PTP_READY,
    CLIENT_WAIT_PTP_ACK,
    CLIENT_READY,
    CLIENT_ARMED,
    CLIENT_RUNNING,
    CLIENT_WAIT_GENERATOR_DONE,
    CLIENT_WAIT_TEST_DONE_ACK
} client_state_t;

typedef struct {
    bool valid;
    protocol_message_type_t type;
    uint8_t bytes[PROTOCOL_TEST_DONE_SIZE];
    size_t size;
    uint64_t retry_deadline_ns;
} client_pending_t;

typedef struct {
    client_state_t state;
    client_pending_t pending;
    bool test_accepted;
    bool generator_started;
    protocol_start_test_t config;
    uint64_t start_deadline_ns;
    uint64_t end_deadline_ns;
} client_lifecycle_t;

typedef struct {
    client_ops_t ops;
    client_endpoint_t server;
    client_lifecycle_t lifecycle;
} client_t;

/*
 * On CLIENT_FATAL, stop dispatching and let firmware clean up before manually
 * calling client_init again. REINIT during normal dispatch cleans up via reset_services.
 */
client_status_t client_init(client_t *client, const client_ops_t *ops,
                            uint32_t server_ipv4);
client_status_t client_handle_event(client_t *client, const client_event_t *event);
client_protocol_state_t client_get_protocol_state(const client_t *client);

#ifdef __cplusplus
}
#endif

#endif
