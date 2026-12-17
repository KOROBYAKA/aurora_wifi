#include "client.h"

#define NS_PER_SECOND UINT64_C(1000000000)
#define RETRY_INTERVAL_NS (2 * NS_PER_SECOND)

static bool add_ns(uint64_t a, uint64_t b, uint64_t *sum)
{
    if (b > UINT64_MAX - a) {
        return false;
    }
    *sum = a + b;
    return true;
}

static client_status_t request_network(client_t *client)
{
    client->lifecycle = (client_lifecycle_t){ .state = CLIENT_IDLE };
    return client->ops.network_init(client->ops.context) ? CLIENT_OK : CLIENT_FATAL;
}

client_status_t client_init(client_t *client, const client_ops_t *ops,
                            uint32_t server_ipv4)
{
    if (!client || !ops || !ops->network_init || !ops->send_control ||
        !ops->ptp_start || !ops->monotonic_now_ns || !ops->synchronized_now_ns ||
        !ops->timer_arm || !ops->timer_cancel || !ops->generator_configure ||
        !ops->generator_start || !ops->generator_stop || !ops->reset_services) {
        return CLIENT_FATAL;
    }

    client->ops = *ops;
    client->server = (client_endpoint_t){ server_ipv4, PROTOCOL_SERVER_PORT };
    return request_network(client);
}

static void send_control(client_t *client, const uint8_t *bytes, size_t size)
{
    /* Local TX failure does not undo pending exchanges or accepted commands. */
    (void)client->ops.send_control(client->ops.context, client->server, bytes, size);
}

static client_status_t arm_timer(client_t *client, client_timer_t timer,
                                 uint64_t deadline_ns)
{
    return client->ops.timer_arm(client->ops.context, timer, deadline_ns)
        ? CLIENT_OK : CLIENT_FATAL;
}

static client_status_t send_reliable(client_t *client, client_state_t wait_state,
                                     const protocol_message_t *message)
{
    client_pending_t *pending = &client->lifecycle.pending;
    pending->size = protocol_encode(message, pending->bytes, sizeof(pending->bytes));
    if (pending->size == 0 ||
        !add_ns(client->ops.monotonic_now_ns(client->ops.context), RETRY_INTERVAL_NS,
                &pending->retry_deadline_ns)) {
        return CLIENT_FATAL;
    }

    pending->valid = true;
    pending->type = message->type;
    send_control(client, pending->bytes, pending->size);
    if (arm_timer(client, CLIENT_TIMER_RETRY, pending->retry_deadline_ns) != CLIENT_OK) {
        return CLIENT_FATAL;
    }
    client->lifecycle.state = wait_state;
    return CLIENT_OK;
}

static bool awaiting_ack(const client_lifecycle_t *life)
{
    return life->pending.valid &&
        ((life->state == CLIENT_WAIT_REG_ACK && life->pending.type == PROTOCOL_REG_REQ) ||
         (life->state == CLIENT_WAIT_PTP_ACK && life->pending.type == PROTOCOL_PTP_SYNC_DONE) ||
         (life->state == CLIENT_WAIT_TEST_DONE_ACK && life->pending.type == PROTOCOL_TEST_DONE));
}

static client_status_t handle_ack(client_t *client, protocol_message_type_t acked_type)
{
    client_lifecycle_t *life = &client->lifecycle;
    if (!awaiting_ack(life) || acked_type != life->pending.type) {
        return CLIENT_OK;
    }

    life->pending.valid = false;
    client->ops.timer_cancel(client->ops.context, CLIENT_TIMER_RETRY);
    if (life->state == CLIENT_WAIT_REG_ACK) {
        if (!client->ops.ptp_start(client->ops.context)) {
            return CLIENT_FATAL;
        }
        life->state = CLIENT_WAIT_PTP_READY;
    } else {
        life->state = CLIENT_READY;
    }
    return CLIENT_OK;
}

static client_status_t handle_retry(client_t *client)
{
    client_lifecycle_t *life = &client->lifecycle;
    if (!awaiting_ack(life)) {
        return CLIENT_OK;
    }

    client_pending_t *pending = &life->pending;
    const uint64_t now = client->ops.monotonic_now_ns(client->ops.context);
    if (now >= pending->retry_deadline_ns) {
        if (!add_ns(now, RETRY_INTERVAL_NS, &pending->retry_deadline_ns)) {
            return CLIENT_FATAL;
        }
        send_control(client, pending->bytes, pending->size);
    }
    return arm_timer(client, CLIENT_TIMER_RETRY, pending->retry_deadline_ns);
}

static bool same_config(const protocol_start_test_t *a, const protocol_start_test_t *b)
{
    return a->start_time_ns == b->start_time_ns && a->duration_s == b->duration_s &&
        a->packet_rate_hz == b->packet_rate_hz && a->packet_size_bytes == b->packet_size_bytes;
}

static client_status_t ack_start(client_t *client)
{
    const protocol_message_t message = {
        .type = PROTOCOL_ACK, .body.acked_type = PROTOCOL_START_TEST
    };
    uint8_t bytes[PROTOCOL_ACK_SIZE];
    const size_t size = protocol_encode(&message, bytes, sizeof(bytes));
    if (size == 0) {
        return CLIENT_FATAL;
    }
    send_control(client, bytes, size);
    return CLIENT_OK;
}

static client_status_t handle_start_test(client_t *client, const protocol_start_test_t *config)
{
    client_lifecycle_t *life = &client->lifecycle;
    if (life->test_accepted) {
        return same_config(&life->config, config) ? ack_start(client) : CLIENT_OK;
    }
    if (life->state != CLIENT_READY || !protocol_start_test_valid(config)) {
        return CLIENT_OK;
    }

    int64_t synchronized_now;
    if (!client->ops.synchronized_now_ns(client->ops.context, &synchronized_now) ||
        config->start_time_ns <= synchronized_now) {
        return CLIENT_OK;
    }
    const uint64_t now = client->ops.monotonic_now_ns(client->ops.context);
    /* After the signed comparison, the positive difference fits in uint64_t. */
    const uint64_t delay = (uint64_t)config->start_time_ns - (uint64_t)synchronized_now;
    uint64_t start;
    uint64_t end;
    if (!add_ns(now, delay, &start) ||
        !add_ns(start, config->duration_s * NS_PER_SECOND, &end)) {
        return CLIENT_OK;
    }

    const client_configure_result_t result = client->ops.generator_configure(
        client->ops.context, config);
    if (result == CLIENT_CONFIG_UNSUPPORTED) {
        return CLIENT_OK;
    }
    if (result != CLIENT_CONFIGURED ||
        arm_timer(client, CLIENT_TIMER_START, start) != CLIENT_OK ||
        arm_timer(client, CLIENT_TIMER_END, end) != CLIENT_OK ||
        client->ops.monotonic_now_ns(client->ops.context) >= start) {
        return CLIENT_FATAL;
    }

    life->config = *config;
    life->start_deadline_ns = start;
    life->end_deadline_ns = end;
    life->test_accepted = true;
    life->state = CLIENT_ARMED;
    return ack_start(client);
}

static client_status_t handle_rx(client_t *client, const client_event_t *event)
{
    const client_endpoint_t source = event->data.rx.source;
    if (source.ipv4 != client->server.ipv4 || source.port != client->server.port) {
        return CLIENT_OK;
    }

    const protocol_message_t *message = &event->data.rx.message;
    switch (message->type) {
    case PROTOCOL_REINIT:
        if (!client->ops.reset_services(client->ops.context)) {
            return CLIENT_FATAL;
        }
        return request_network(client);
    case PROTOCOL_ACK:
        return handle_ack(client, message->body.acked_type);
    case PROTOCOL_START_TEST:
        return handle_start_test(client, &message->body.start_test);
    case PROTOCOL_REG_REQ:
        break;
    case PROTOCOL_PTP_SYNC:
        if (client->lifecycle.state == CLIENT_RUNNING &&
            client->ops.ptp_resync) {
            const uint64_t now = client->ops.monotonic_now_ns(client->ops.context);
            if (now >= client->lifecycle.start_deadline_ns &&
                now < client->lifecycle.end_deadline_ns) {
                client->ops.ptp_resync(client->ops.context);
            }
        }
        break;
    case PROTOCOL_PTP_SYNC_DONE:
    case PROTOCOL_TEST_DATA:
    case PROTOCOL_TEST_DONE:
        break;
    }
    return CLIENT_OK;
}

static client_status_t handle_test_timer(client_t *client, client_timer_t timer)
{
    client_lifecycle_t *life = &client->lifecycle;
    if (life->state != CLIENT_ARMED &&
        !(life->state == CLIENT_RUNNING && timer == CLIENT_TIMER_END)) {
        return CLIENT_OK;
    }

    const uint64_t now = client->ops.monotonic_now_ns(client->ops.context);
    if (now >= life->end_deadline_ns) {
        client->ops.timer_cancel(client->ops.context, CLIENT_TIMER_START);
        client->ops.timer_cancel(client->ops.context, CLIENT_TIMER_END);
        if (!client->ops.generator_stop(client->ops.context)) {
            return CLIENT_FATAL;
        }
        life->state = CLIENT_WAIT_GENERATOR_DONE;
        return CLIENT_OK;
    }
    if (timer == CLIENT_TIMER_END) {
        return arm_timer(client, timer, life->end_deadline_ns);
    }
    if (now < life->start_deadline_ns) {
        return arm_timer(client, timer, life->start_deadline_ns);
    }
    if (!client->ops.generator_start(client->ops.context, &life->config,
                                     life->end_deadline_ns)) {
        return CLIENT_FATAL;
    }

    life->generator_started = true;
    life->state = CLIENT_RUNNING;
    return CLIENT_OK;
}

static client_status_t handle_generator_done(client_t *client, protocol_test_done_t counters)
{
    const client_lifecycle_t *life = &client->lifecycle;
    if (life->state != CLIENT_WAIT_GENERATOR_DONE) {
        return CLIENT_OK;
    }
    if (counters.submitted > counters.generated ||
        (!life->generator_started && counters.generated != 0)) {
        return CLIENT_FATAL;
    }

    const protocol_message_t report = { .type = PROTOCOL_TEST_DONE, .body.test_done = counters };
    return send_reliable(client, CLIENT_WAIT_TEST_DONE_ACK, &report);
}

client_status_t client_handle_event(client_t *client, const client_event_t *event)
{
    if (!client || !event) {
        return CLIENT_FATAL;
    }

    switch (event->type) {
    case CLIENT_EVENT_NETWORK_READY:
        if (client->lifecycle.state == CLIENT_IDLE) {
            const protocol_message_t message = { .type = PROTOCOL_REG_REQ };
            return send_reliable(client, CLIENT_WAIT_REG_ACK, &message);
        }
        break;
    case CLIENT_EVENT_RX_MESSAGE:
        return handle_rx(client, event);
    case CLIENT_EVENT_PTP_READY:
        if (client->lifecycle.state == CLIENT_WAIT_PTP_READY) {
            const protocol_message_t message = { .type = PROTOCOL_PTP_SYNC_DONE };
            return send_reliable(client, CLIENT_WAIT_PTP_ACK, &message);
        }
        break;
    case CLIENT_EVENT_RETRY_TIMEOUT:
        return handle_retry(client);
    case CLIENT_EVENT_START_TIME_REACHED:
        return handle_test_timer(client, CLIENT_TIMER_START);
    case CLIENT_EVENT_TEST_TIMEOUT:
        return handle_test_timer(client, CLIENT_TIMER_END);
    case CLIENT_EVENT_GENERATOR_DONE:
        return handle_generator_done(client, event->data.final_counters);
    }
    return CLIENT_OK;
}

client_protocol_state_t client_get_protocol_state(const client_t *client)
{
    switch (client->lifecycle.state) {
    case CLIENT_IDLE:
        return CLIENT_PROTOCOL_IDLE;
    case CLIENT_WAIT_REG_ACK:
        return CLIENT_PROTOCOL_REGISTERING;
    case CLIENT_WAIT_PTP_READY:
    case CLIENT_WAIT_PTP_ACK:
        return CLIENT_PROTOCOL_SYNCHRONIZING;
    case CLIENT_READY:
        return CLIENT_PROTOCOL_READY;
    case CLIENT_ARMED:
        return CLIENT_PROTOCOL_ARMED;
    case CLIENT_RUNNING:
        return CLIENT_PROTOCOL_RUNNING;
    case CLIENT_WAIT_GENERATOR_DONE:
    case CLIENT_WAIT_TEST_DONE_ACK:
        return CLIENT_PROTOCOL_FINISHED;
    }
    return CLIENT_PROTOCOL_IDLE;
}
