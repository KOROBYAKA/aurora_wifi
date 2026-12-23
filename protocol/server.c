#include "server.h"

#define NS_PER_MS UINT64_C(1000000)
#define NS_PER_SECOND UINT64_C(1000000000)

static bool add_u64(uint64_t a, uint64_t b, uint64_t *sum)
{
    if (b > UINT64_MAX - a) {
        return false;
    }
    *sum = a + b;
    return true;
}

server_config_t server_default_config(void)
{
    return (server_config_t){
        .start_delay_ms = SERVER_DEFAULT_START_DELAY_MS,
        .rx_grace_ns = SERVER_DEFAULT_RX_GRACE_NS,
        .start_retry_interval_ms = SERVER_DEFAULT_START_RETRY_INTERVAL_MS,
        .start_retry_safety_ms = SERVER_DEFAULT_START_RETRY_SAFETY_MS
    };
}

server_status_t server_init(server_t *server, const server_ops_t *ops,
                            const server_config_t *config, server_sta_t *stations,
                            size_t capacity)
{
    if (!server || !ops || !config || !stations || !ops->send_unicast ||
        !ops->send_broadcast || !ops->monotonic_now_ns ||
        !ops->timer_arm || !ops->timer_cancel || !ops->experiment_finished ||
        config->expected_sta_count == 0 ||
        config->expected_sta_count > capacity) {
        return SERVER_FATAL;
    }

    const protocol_start_test_t test = {
        .start_delay_ms = config->start_delay_ms,
        .duration_s = config->duration_s,
        .packet_rate_hz = config->packet_rate_hz,
        .packet_size_bytes = config->packet_size_bytes
    };
    if (!protocol_start_test_valid(&test)) {
        return SERVER_FATAL;
    }

    *server = (server_t){
        .ops = *ops, .config = *config, .state = SERVER_WAITING_FOR_ALL_STA,
        .stations = stations
    };
    if (server->config.start_retry_interval_ms == 0) {
        server->config.start_retry_interval_ms = SERVER_DEFAULT_START_RETRY_INTERVAL_MS;
    }
    if (server->config.start_retry_safety_ms == 0) {
        server->config.start_retry_safety_ms = SERVER_DEFAULT_START_RETRY_SAFETY_MS;
    }
    const protocol_message_t start = { .type = PROTOCOL_START_TEST, .body.start_test = test };
    if (protocol_encode(&start, server->start_message, sizeof(server->start_message)) !=
        PROTOCOL_START_TEST_SIZE) {
        return SERVER_FATAL;
    }

    const protocol_message_t reinit = { .type = PROTOCOL_REINIT };
    uint8_t bytes[PROTOCOL_HEADER_SIZE];
    const size_t size = protocol_encode(&reinit, bytes, sizeof(bytes));
    if (size != PROTOCOL_HEADER_SIZE ||
        !server->ops.send_broadcast(server->ops.context, PROTOCOL_STA_PORT, bytes, size)) {
        return SERVER_FATAL;
    }
    return SERVER_OK;
}

static server_sta_t *find_station(server_t *server, uint32_t ipv4)
{
    for (size_t i = 0; i < server->sta_count; ++i) {
        if (server->stations[i].endpoint.ipv4 == ipv4) {
            return &server->stations[i];
        }
    }
    return NULL;
}

static void send_ack(server_t *server, const server_sta_t *sta, protocol_message_type_t type)
{
    const protocol_message_t ack = { .type = PROTOCOL_ACK, .body.acked_type = type };
    uint8_t bytes[PROTOCOL_ACK_SIZE];
    const size_t size = protocol_encode(&ack, bytes, sizeof(bytes));
    (void)server->ops.send_unicast(server->ops.context, sta->endpoint, bytes, size);
}

static void finish(server_t *server)
{
    if (server->state == SERVER_FINISHED) {
        return;
    }
    server->state = SERVER_FINISHED;
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START);
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_RX_CUTOFF);
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START_RETRY);
    server->ops.experiment_finished(server->ops.context, server->stations, server->sta_count);
}

/* Re-encode the cached START_TEST message with an updated start_delay_ms,
 * preserving the other test parameters. Returns the encoded size, or zero on failure.
 */
static size_t rewrite_start_delay(const server_t *server, uint32_t delay_ms,
                                  uint8_t *out, size_t capacity)
{
    protocol_message_t message;
    if (!protocol_decode(server->start_message, PROTOCOL_START_TEST_SIZE, &message) ||
        message.type != PROTOCOL_START_TEST) {
        return 0;
    }
    message.body.start_test.start_delay_ms = delay_ms;
    return protocol_encode(&message, out, capacity);
}

/* Round-robin pick of the next unacked station starting at server->start_retry_cursor.
 * Returns NULL if every station has acked.
 */
static server_sta_t *next_unacked(server_t *server)
{
    for (size_t i = 0; i < server->sta_count; ++i) {
        const size_t idx = (server->start_retry_cursor + i) % server->sta_count;
        if (!server->stations[idx].start_acked) {
            server->start_retry_cursor = (idx + 1) % server->sta_count;
            return &server->stations[idx];
        }
    }
    return NULL;
}

/* Emit one START_TEST unicast to the next unacked station (if any) and rearm the
 * retry timer. Stops retrying cleanly when every STA has acked or the remaining
 * window to the absolute start deadline is below the safety margin. */
static server_status_t start_retry_tick(server_t *server)
{
    if (server->state != SERVER_ARMED) {
        return SERVER_OK;
    }

    const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
    const uint64_t safety_ns = (uint64_t)server->config.start_retry_safety_ms * NS_PER_MS;
    if (now + safety_ns >= server->start_deadline_ns) {
        /* No time left to deliver and process a retry safely; give up. */
        server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START_RETRY);
        return SERVER_OK;
    }

    server_sta_t *sta = next_unacked(server);
    if (!sta) {
        server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START_RETRY);
        return SERVER_OK;
    }

    const uint64_t remaining_ns = server->start_deadline_ns - now;
    const uint32_t remaining_ms = (uint32_t)(remaining_ns / NS_PER_MS);

    uint8_t encoded[PROTOCOL_START_TEST_SIZE];
    const size_t size = rewrite_start_delay(server, remaining_ms,
                                            encoded, sizeof(encoded));
    if (size != PROTOCOL_START_TEST_SIZE) {
        return SERVER_FATAL;
    }
    (void)server->ops.send_unicast(server->ops.context, sta->endpoint, encoded, size);

    uint64_t next;
    if (!add_u64(now, (uint64_t)server->config.start_retry_interval_ms * NS_PER_MS,
                 &next)) {
        return SERVER_FATAL;
    }
    return server->ops.timer_arm(server->ops.context, SERVER_TIMER_START_RETRY, next)
        ? SERVER_OK : SERVER_FATAL;
}

/* Compute deadlines, arm timers, and drive the first START_TEST unicast immediately.
 * Replaces the earlier single-broadcast mechanism with round-robin unicast retries
 * that ACK per STA; per-message start_delay_ms is rewritten each tick so all STAs
 * target the same absolute start moment regardless of when they first receive it.
 */
static server_status_t broadcast_start(server_t *server)
{
    const server_config_t *config = &server->config;
    const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
    uint64_t start;
    uint64_t end;
    uint64_t cutoff;
    if (!add_u64(now, (uint64_t)config->start_delay_ms * NS_PER_MS, &start) ||
        !add_u64(start, (uint64_t)config->duration_s * NS_PER_SECOND, &end) ||
        !add_u64(end, config->rx_grace_ns, &cutoff)) {
        return SERVER_FATAL;
    }

    server->broadcast_monotonic_ns = now;
    server->start_deadline_ns = start;
    server->test_end_deadline_ns = end;
    server->rx_cutoff_deadline_ns = cutoff;
    server->start_retry_cursor = 0;
    if (!server->ops.timer_arm(server->ops.context, SERVER_TIMER_START, start) ||
        !server->ops.timer_arm(server->ops.context, SERVER_TIMER_RX_CUTOFF, cutoff)) {
        return SERVER_FATAL;
    }
    server->state = SERVER_ARMED;
    return start_retry_tick(server);
}

static server_status_t register_station(server_t *server, server_endpoint_t source,
                                        server_sta_t *sta)
{
    if (sta) {
        /* Re-ACK duplicates without changing registry size or state. */
        send_ack(server, sta, PROTOCOL_REG_REQ);
        return SERVER_OK;
    }
    if (server->state != SERVER_WAITING_FOR_ALL_STA) {
        return SERVER_OK;
    }
    sta = &server->stations[server->sta_count++];
    *sta = (server_sta_t){ .endpoint = source, .registered = true };
    send_ack(server, sta, PROTOCOL_REG_REQ);
    return server->sta_count == server->config.expected_sta_count
        ? broadcast_start(server) : SERVER_OK;
}

static void handle_ack(server_t *server, server_sta_t *sta, protocol_message_type_t type)
{
    /* Only START_TEST acceptance is tracked here; REG_REQ/TEST_DONE ACKs are
     * sent by the server, not received. The retry tick walks the registry
     * each firing and stops itself once every STA has acked. */
    if (type == PROTOCOL_START_TEST) {
        sta->start_acked = true;
        bool all = true;
        for (size_t i = 0; i < server->sta_count; ++i) {
            if (!server->stations[i].start_acked) {
                all = false;
                break;
            }
        }
        if (all) {
            server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START_RETRY);
        }
    }
}

static void handle_data(const server_t *server, server_sta_t *sta, const server_event_t *event)
{
    const protocol_test_data_t *data = &event->rx.message.body.test_data;
    const size_t size = event->rx.payload_size;
    if (size == (size_t)PROTOCOL_TEST_DATA_HEADER_SIZE + data->length &&
        size == server->config.packet_size_bytes) {
        ++sta->received_count;
    }
}

static void handle_report(server_t *server, server_sta_t *sta, protocol_test_done_t report)
{
    if (report.submitted > report.generated) {
        return;
    }
    if (!sta->has_report) {
        sta->report = report;
        sta->has_report = true;
    } else if (sta->report.generated != report.generated || sta->report.submitted != report.submitted) {
        /* A conflicting duplicate is ignored; the first accepted report is final. */
        return;
    }
    send_ack(server, sta, PROTOCOL_TEST_DONE);
}

static server_status_t handle_rx(server_t *server, const server_event_t *event)
{
    const server_endpoint_t source = event->rx.source;
    if (source.port != PROTOCOL_STA_PORT) {
        return SERVER_OK;
    }
    server_sta_t *sta = find_station(server, source.ipv4);
    const protocol_message_t *message = &event->rx.message;
    if (message->type == PROTOCOL_REG_REQ) {
        return register_station(server, source, sta);
    }
    if (!sta || server->state < SERVER_ARMED) {
        return SERVER_OK;
    }

    switch (message->type) {
    case PROTOCOL_ACK:
        handle_ack(server, sta, message->body.acked_type);
        break;
    case PROTOCOL_TEST_DATA:
        handle_data(server, sta, event);
        break;
    case PROTOCOL_TEST_DONE:
        handle_report(server, sta, message->body.test_done);
        break;
    case PROTOCOL_REG_REQ:
    case PROTOCOL_START_TEST:
    case PROTOCOL_REINIT:
        break;
    }
    return SERVER_OK;
}

server_status_t server_handle_event(server_t *server, const server_event_t *event)
{
    if (!server || !event) {
        return SERVER_FATAL;
    }
    if (server->state == SERVER_FINISHED) {
        return SERVER_OK;
    }

    const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
    const bool scheduled = server->state >= SERVER_ARMED;
    /* Check cutoff before dispatch, even if its timer notification is delayed. */
    if (scheduled && now >= server->rx_cutoff_deadline_ns) {
        finish(server);
        return SERVER_OK;
    }
    if (server->state == SERVER_ARMED && now >= server->start_deadline_ns) {
        server->state = SERVER_RUNNING;
    }

    switch (event->type) {
    case SERVER_EVENT_RX_MESSAGE:
        return handle_rx(server, event);
    case SERVER_EVENT_START_TIME_REACHED:
        if (scheduled && now < server->start_deadline_ns) {
            return server->ops.timer_arm(server->ops.context, SERVER_TIMER_START,
                                         server->start_deadline_ns)
                ? SERVER_OK : SERVER_FATAL;
        }
        break;
    case SERVER_EVENT_RX_CUTOFF:
        if (scheduled) {
            return server->ops.timer_arm(server->ops.context, SERVER_TIMER_RX_CUTOFF,
                                         server->rx_cutoff_deadline_ns)
                ? SERVER_OK : SERVER_FATAL;
        }
        break;
    case SERVER_EVENT_START_RETRY_TICK:
        return start_retry_tick(server);
    }
    return SERVER_OK;
}

server_state_t server_get_state(const server_t *server)
{
    return server->state;
}

const server_sta_t *server_get_stations(const server_t *server, size_t *count)
{
    if (count) {
        *count = server->sta_count;
    }
    return server->stations;
}
