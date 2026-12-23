#include "server.h"

#define NS_PER_US UINT64_C(1000)
#define NS_PER_SECOND UINT64_C(1000000000)
#define RETRY_INTERVAL_NS (2 * NS_PER_SECOND)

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
        .start_lead_ns = SERVER_DEFAULT_START_LEAD_NS,
        .rx_grace_ns = SERVER_DEFAULT_RX_GRACE_NS
    };
}

server_status_t server_init(server_t *server, const server_ops_t *ops,
                            const server_config_t *config, server_sta_t *stations,
                            size_t capacity)
{
    if (!server || !ops || !config || !stations || !ops->send_unicast ||
        !ops->send_broadcast || !ops->monotonic_now_ns || !ops->clock_sample ||
        !ops->timer_arm || !ops->timer_cancel || !ops->experiment_finished ||
        config->expected_sta_count == 0 ||
        config->expected_sta_count > capacity || config->start_lead_ns == 0) {
        return SERVER_FATAL;
    }

    const protocol_start_test_t test = {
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

    const protocol_message_t reinit = { .type = PROTOCOL_REINIT };
    uint8_t bytes[PROTOCOL_HEADER_SIZE];
    const size_t size = protocol_encode(&reinit, bytes, sizeof(bytes));
    (void)server->ops.send_broadcast(server->ops.context, PROTOCOL_STA_PORT, bytes, size);
    return SERVER_OK;
}

static server_status_t arm_timer(server_t *server, server_timer_t timer, uint64_t deadline)
{
    return server->ops.timer_arm(server->ops.context, timer, deadline)
        ? SERVER_OK : SERVER_FATAL;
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
    server->state = SERVER_FINISHED;
    for (size_t i = 0; i < server->sta_count; ++i) {
        server->stations[i].start_pending = false;
    }
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_RETRY);
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_START);
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_RX_CUTOFF);
    server->ops.experiment_finished(server->ops.context, server->stations, server->sta_count);
}

static server_status_t schedule_retry(server_t *server)
{
    uint64_t next = server->rx_cutoff_deadline_ns;
    for (size_t i = 0; i < server->sta_count; ++i) {
        const server_sta_t *sta = &server->stations[i];
        if (sta->start_pending && sta->retry_deadline_ns < next) {
            next = sta->retry_deadline_ns;
        }
    }
    if (next == server->rx_cutoff_deadline_ns) {
        server->ops.timer_cancel(server->ops.context, SERVER_TIMER_RETRY);
        return SERVER_OK;
    }
    return arm_timer(server, SERVER_TIMER_RETRY, next);
}

static void send_start(server_t *server, server_sta_t *sta, uint64_t now)
{
    /* A retry at or beyond cutoff will not be sent; this also avoids overflow. */
    const uint64_t remaining = server->rx_cutoff_deadline_ns - now;
    sta->retry_deadline_ns = now + (remaining < RETRY_INTERVAL_NS ? remaining : RETRY_INTERVAL_NS);
    sta->start_pending = true;
    (void)server->ops.send_unicast(server->ops.context, sta->endpoint,
                                  server->start_message, sizeof(server->start_message));
}

static server_status_t configure_stations(server_t *server)
{
    const server_config_t *config = &server->config;
    protocol_clock_sample_t sample;
    if (!server->ops.clock_sample(server->ops.context, &sample)) {
        return SERVER_FATAL;
    }
    const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
    uint64_t offset_ns;
    if (sample.monotonic_ns > now ||
        !add_u64(now - sample.monotonic_ns, config->start_lead_ns, &offset_ns)) {
        return SERVER_FATAL;
    }
    // Round up on the TSF grid without taking the sample age out of the start lead.
    const uint64_t offset_us = offset_ns / NS_PER_US + (offset_ns % NS_PER_US != 0);
    if (offset_us > UINT64_MAX / NS_PER_US ||
        !add_u64(sample.tsf_us, offset_us, &server->start_tsf_us) ||
        !add_u64(sample.monotonic_ns, offset_us * NS_PER_US, &server->start_deadline_ns) ||
        !add_u64(server->start_deadline_ns, config->duration_s * NS_PER_SECOND,
                 &server->test_end_deadline_ns) ||
        !add_u64(server->test_end_deadline_ns, config->rx_grace_ns,
                 &server->rx_cutoff_deadline_ns)) {
        return SERVER_FATAL;
    }

    const protocol_message_t message = {
        .type = PROTOCOL_START_TEST,
        .body.start_test = {
            .start_tsf_us = server->start_tsf_us,
            .duration_s = config->duration_s,
            .packet_rate_hz = config->packet_rate_hz,
            .packet_size_bytes = config->packet_size_bytes
        }
    };
    if (protocol_encode(&message, server->start_message, sizeof(server->start_message)) == 0 ||
        arm_timer(server, SERVER_TIMER_START, server->start_deadline_ns) != SERVER_OK ||
        arm_timer(server, SERVER_TIMER_RX_CUTOFF, server->rx_cutoff_deadline_ns) != SERVER_OK) {
        return SERVER_FATAL;
    }

    server->state = SERVER_CONFIGURING;
    for (size_t i = 0; i < server->sta_count; ++i) {
        const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
        if (now >= server->rx_cutoff_deadline_ns) {
            finish(server);
            return SERVER_OK;
        }
        send_start(server, &server->stations[i], now);
    }
    return schedule_retry(server);
}

static server_status_t handle_retry(server_t *server)
{
    if (server->state != SERVER_CONFIGURING) {
        return SERVER_OK;
    }
    for (size_t i = 0; i < server->sta_count; ++i) {
        server_sta_t *sta = &server->stations[i];
        if (!sta->start_pending) {
            continue;
        }
        const uint64_t now = server->ops.monotonic_now_ns(server->ops.context);
        if (now >= server->rx_cutoff_deadline_ns) {
            finish(server);
            return SERVER_OK;
        }
        if (now >= sta->retry_deadline_ns) {
            send_start(server, sta, now);
        }
    }
    return schedule_retry(server);
}

static server_status_t register_station(server_t *server, server_endpoint_t source,
                                        server_sta_t *sta)
{
    if (sta) {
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
        ? configure_stations(server) : SERVER_OK;
}

static server_status_t handle_ack(server_t *server, server_sta_t *sta,
                                  protocol_message_type_t type, uint64_t now)
{
    if (server->state != SERVER_CONFIGURING || !sta->start_pending ||
        type != PROTOCOL_START_TEST) {
        return SERVER_OK;
    }
    sta->start_pending = false;
    sta->start_acked = true;
    for (size_t i = 0; i < server->sta_count; ++i) {
        if (!server->stations[i].start_acked) {
            return schedule_retry(server);
        }
    }
    server->ops.timer_cancel(server->ops.context, SERVER_TIMER_RETRY);
    server->state = now < server->start_deadline_ns ? SERVER_ARMED : SERVER_RUNNING;
    return SERVER_OK;
}

static void handle_data(const server_t *server, server_sta_t *sta, const server_event_t *event)
{
    const protocol_test_data_t *data = &event->rx.message.body.test_data;
    const size_t size = event->rx.payload_size;
    if (size == (size_t)PROTOCOL_TEST_DATA_HEADER_SIZE + data->length &&
        size <= server->config.packet_size_bytes) {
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
        return;
    }
    send_ack(server, sta, PROTOCOL_TEST_DONE);
}

static server_status_t handle_rx(server_t *server, const server_event_t *event, uint64_t now)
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
    if (!sta) {
        return SERVER_OK;
    }

    const bool receiving = server->state >= SERVER_CONFIGURING && now >= server->start_deadline_ns;
    switch (message->type) {
    case PROTOCOL_ACK:
        return handle_ack(server, sta, message->body.acked_type, now);
    case PROTOCOL_TEST_DATA:
        if (receiving) {
            handle_data(server, sta, event);
        }
        break;
    case PROTOCOL_TEST_DONE:
        if (receiving) {
            handle_report(server, sta, message->body.test_done);
        }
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
    const bool scheduled = server->state >= SERVER_CONFIGURING;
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
        return handle_rx(server, event, now);
    case SERVER_EVENT_RETRY_TIMEOUT:
        return handle_retry(server);
    case SERVER_EVENT_START_TIME_REACHED:
        if (scheduled && now < server->start_deadline_ns) {
            return arm_timer(server, SERVER_TIMER_START, server->start_deadline_ns);
        }
        break;
    case SERVER_EVENT_RX_CUTOFF:
        if (scheduled) {
            return arm_timer(server, SERVER_TIMER_RX_CUTOFF, server->rx_cutoff_deadline_ns);
        }
        break;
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
