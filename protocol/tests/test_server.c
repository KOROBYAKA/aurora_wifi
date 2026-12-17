#include "../server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECOND UINT64_C(1000000000)
#define MONO_BASE (100 * SECOND)
#define REAL_BASE INT64_C(1700000000000000000)
#define LEAD (5 * SECOND)
#define GRACE (2 * SECOND)
#define RETRY (2 * SECOND)
#define SEND_STEP (SECOND / 10)
#define MONO_START (MONO_BASE + LEAD)
#define MONO_END (MONO_START + DURATION * SECOND)
#define MONO_CUTOFF (MONO_END + GRACE)
#define REAL_START (REAL_BASE + (int64_t)LEAD)
#define REAL_CUTOFF (REAL_START + (int64_t)(DURATION * SECOND + GRACE))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

enum { DURATION = 2, RATE = 73, PACKET_SIZE = 64, DATA_HEADER = 17 };

static const server_endpoint_t a = { UINT32_C(0xc0000201), 5050 };
static const server_endpoint_t b = { UINT32_C(0xc0000202), 5050 };
static const server_endpoint_t c = { UINT32_C(0xc0000203), 5050 };
static const server_endpoint_t unknown = { UINT32_C(0xc0000204), 5050 };
static const server_endpoint_t wrong_port = { UINT32_C(0xc0000201), 8080 };
static const char *test_name;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "test_server.c:%d: %s: %s\n", __LINE__, test_name, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

typedef struct {
    server_endpoint_t to;
    size_t size;
    uint8_t bytes[PROTOCOL_START_TEST_SIZE];
} tx_t;

typedef struct {
    uint64_t mono_ns;
    int64_t real_ns;
    uint64_t start_send_step_ns;
    bool fail_start_send;
    bool fail_ptp_sync_send;
    bool fail_ptp_timer_arm;
    size_t broadcast_count;
    tx_t tx[32];
    size_t tx_count;
    uint64_t deadline[SERVER_TIMER_PTP_SYNC + 1]; /* Zero means disarmed. */
    server_measurement_t measurement;
    size_t measurement_count;
    server_sta_t results[4];
    size_t result_count;
    size_t finish_count;
} mock_t;

typedef struct {
    server_t server;
    server_sta_t storage[4];
    mock_t mock;
} fixture_t;

static bool send_unicast(void *context, server_endpoint_t to, const uint8_t *bytes,
                         size_t size)
{
    mock_t *m = context;
    CHECK(m->tx_count < ARRAY_SIZE(m->tx));
    tx_t *tx = &m->tx[m->tx_count++];
    CHECK(bytes && size >= PROTOCOL_HEADER_SIZE && size <= sizeof(tx->bytes));
    tx->to = to;
    tx->size = size;
    memcpy(tx->bytes, bytes, size);
    if (bytes[1] == PROTOCOL_START_TEST) {
        m->mono_ns += m->start_send_step_ns;
        m->real_ns += (int64_t)m->start_send_step_ns;
        return !m->fail_start_send;
    }
    if (bytes[1] == PROTOCOL_PTP_SYNC) {
        return !m->fail_ptp_sync_send;
    }
    return true;
}

static bool send_broadcast(void *context, uint16_t port, const uint8_t *bytes, size_t size)
{
    mock_t *m = context;
    const uint8_t reinit[] = { 2, PROTOCOL_REINIT };
    CHECK(++m->broadcast_count == 1);
    CHECK(port == 5050 && bytes && size == sizeof(reinit));
    CHECK(memcmp(bytes, reinit, size) == 0);
    return true;
}

static uint64_t monotonic_now(void *context)
{
    return ((mock_t *)context)->mono_ns;
}

static bool realtime_now(void *context, int64_t *now)
{
    *now = ((mock_t *)context)->real_ns;
    return true;
}

static bool timer_arm(void *context, server_timer_t timer, uint64_t deadline)
{
    mock_t *m = context;
    CHECK((size_t)timer < ARRAY_SIZE(m->deadline));
    if (timer == SERVER_TIMER_PTP_SYNC && m->fail_ptp_timer_arm) {
        return false;
    }
    m->deadline[timer] = deadline;
    return true;
}

static void timer_cancel(void *context, server_timer_t timer)
{
    mock_t *m = context;
    CHECK((size_t)timer < ARRAY_SIZE(m->deadline));
    m->deadline[timer] = 0;
}

static void submit_measurement(void *context, const server_measurement_t *measurement)
{
    mock_t *m = context;
    m->measurement = *measurement;
    ++m->measurement_count;
}

static void experiment_finished(void *context, const server_sta_t *stations, size_t count)
{
    mock_t *m = context;
    CHECK(++m->finish_count == 1);
    CHECK(count <= ARRAY_SIZE(m->results));
    memcpy(m->results, stations, count * sizeof(*stations));
    m->result_count = count;
}

static void init_with_interval(fixture_t *f, size_t count, uint64_t interval)
{
    *f = (fixture_t){ .mock = { .mono_ns = MONO_BASE - SECOND,
                               .real_ns = REAL_BASE - (int64_t)SECOND } };
    const server_ops_t ops = {
        .context = &f->mock, .send_unicast = send_unicast, .send_broadcast = send_broadcast,
        .monotonic_now_ns = monotonic_now, .realtime_now_ns = realtime_now,
        .timer_arm = timer_arm, .timer_cancel = timer_cancel,
        .submit_measurement = submit_measurement, .experiment_finished = experiment_finished
    };
    const server_config_t config = {
        .expected_sta_count = count, .duration_s = DURATION, .packet_rate_hz = RATE,
        .packet_size_bytes = PACKET_SIZE, .start_lead_ns = LEAD, .rx_grace_ns = GRACE,
        .ptp_sync_interval_ns = interval
    };
    CHECK(server_init(&f->server, &ops, &config, f->storage, ARRAY_SIZE(f->storage)) == SERVER_OK);
    CHECK(server_get_state(&f->server) == SERVER_WAITING_FOR_ALL_STA);
    CHECK(f->mock.broadcast_count == 1 && f->mock.tx_count == 0);
}

static void init(fixture_t *f, size_t count)
{
    init_with_interval(f, count, 0);
}

static bool same_endpoint(server_endpoint_t lhs, server_endpoint_t rhs)
{
    return lhs.ipv4 == rhs.ipv4 && lhs.port == rhs.port;
}

static const server_sta_t *registry(const fixture_t *f, size_t expected_count)
{
    size_t count;
    const server_sta_t *stations = server_get_stations(&f->server, &count);
    CHECK(count == expected_count);
    CHECK(count == 0 || stations == f->storage);
    return stations;
}

static void dispatch(fixture_t *f, server_event_t ev)
{
    CHECK(server_handle_event(&f->server, &ev) == SERVER_OK);
}

static void timeout(fixture_t *f, server_timer_t timer, server_event_type_t event)
{
    f->mock.deadline[timer] = 0;
    dispatch(f, (server_event_t){ .type = event });
}

static void receive(fixture_t *f, server_endpoint_t from, protocol_message_t message,
                    size_t size, int64_t rx)
{
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_RX_MESSAGE,
                                 .rx = { .message = message, .source = from,
                                         .payload_size = size, .rx_timestamp_ns = rx } });
}

static void control(fixture_t *f, server_endpoint_t from, protocol_message_type_t type)
{
    receive(f, from, (protocol_message_t){ .type = type }, PROTOCOL_HEADER_SIZE, 0);
}

static void ack(fixture_t *f, server_endpoint_t from, protocol_message_type_t type)
{
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_ACK, .body.acked_type = type },
            PROTOCOL_ACK_SIZE, 0);
}

static void report(fixture_t *f, server_endpoint_t from, uint64_t generated, uint64_t submitted)
{
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_TEST_DONE,
                                         .body.test_done = { generated, submitted } },
            PROTOCOL_TEST_DONE_SIZE, 0);
}

static void data(fixture_t *f, server_endpoint_t from, uint16_t padding, size_t size,
                 int64_t rx, uint32_t seq, uint8_t tag)
{
    size_t sends = f->mock.tx_count;
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_TEST_DATA,
                                         .body.test_data = { padding, seq, REAL_START, tag } },
            size, rx);
    CHECK(f->mock.tx_count == sends);
}

static void expect_measurement(const fixture_t *f, size_t count, uint32_t ipv4, uint8_t tag,
                               uint32_t seq, int64_t rx, size_t size)
{
    CHECK(f->mock.measurement_count == count);
    const server_measurement_t *m = &f->mock.measurement;
    CHECK(m->src_ipv4 == ipv4 && m->sta_tag == tag);
    CHECK(m->seq_id == seq && m->packet_size_bytes == size);
    CHECK(m->tx_timestamp_ns == REAL_START && m->rx_timestamp_ns == rx);
}

static void expect_ack(const fixture_t *f, size_t at, server_endpoint_t to,
                       protocol_message_type_t type)
{
    CHECK(at < f->mock.tx_count);
    const tx_t *tx = &f->mock.tx[at];
    const uint8_t expected[] = { 2, PROTOCOL_ACK, (uint8_t)type };
    CHECK(same_endpoint(tx->to, to) && tx->size == sizeof(expected));
    CHECK(memcmp(tx->bytes, expected, sizeof(expected)) == 0);
}

static void register_sta(fixture_t *f, server_endpoint_t from)
{
    size_t at = f->mock.tx_count;
    control(f, from, PROTOCOL_REG_REQ);
    CHECK(f->mock.tx_count == at + 1);
    expect_ack(f, at, from, PROTOCOL_REG_REQ);
}

static size_t configure(fixture_t *f, server_endpoint_t last_sync, size_t count)
{
    size_t at = f->mock.tx_count;
    f->mock.mono_ns = MONO_BASE;
    f->mock.real_ns = REAL_BASE;
    control(f, last_sync, PROTOCOL_PTP_SYNC_DONE);
    CHECK(server_get_state(&f->server) == SERVER_CONFIGURING);
    CHECK(f->mock.tx_count == at + 1 + count);
    expect_ack(f, at, last_sync, PROTOCOL_PTP_SYNC_DONE);
    CHECK(f->mock.deadline[SERVER_TIMER_START] == MONO_START);
    CHECK(f->mock.deadline[SERVER_TIMER_RX_CUTOFF] == MONO_CUTOFF);
    CHECK(f->mock.deadline[SERVER_TIMER_RETRY] == MONO_BASE + RETRY);
    return at + 1;
}

static void enter_running(fixture_t *f, size_t count, uint64_t interval)
{
    const server_endpoint_t order[] = { a, b, c };
    CHECK(count > 0 && count <= ARRAY_SIZE(order));
    init_with_interval(f, count, interval);
    for (size_t i = 0; i < count; ++i) {
        register_sta(f, order[i]);
    }
    for (size_t i = 0; i + 1 < count; ++i) {
        control(f, order[i], PROTOCOL_PTP_SYNC_DONE);
    }
    configure(f, order[count - 1], count);
    for (size_t i = 0; i < count; ++i) {
        ack(f, order[i], PROTOCOL_START_TEST);
    }
    CHECK(server_get_state(&f->server) == SERVER_ARMED);
    f->mock.mono_ns = MONO_START;
    timeout(f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f->server) == SERVER_RUNNING);
}

static void expect_ptp_sync(const fixture_t *f, size_t at, server_endpoint_t to)
{
    CHECK(at < f->mock.tx_count);
    const tx_t *tx = &f->mock.tx[at];
    const uint8_t expected[] = { PROTOCOL_VERSION, PROTOCOL_PTP_SYNC };
    CHECK(same_endpoint(tx->to, to) && tx->size == sizeof(expected));
    CHECK(memcmp(tx->bytes, expected, sizeof(expected)) == 0);
}

static void expect_start(const tx_t *tx, server_endpoint_t to)
{
    protocol_message_t decoded;
    CHECK(same_endpoint(tx->to, to) && tx->size == PROTOCOL_START_TEST_SIZE);
    CHECK(protocol_decode(tx->bytes, tx->size, &decoded));
    CHECK(decoded.type == PROTOCOL_START_TEST);
    const protocol_start_test_t *start = &decoded.body.start_test;
    CHECK(start->start_time_ns == REAL_START && start->duration_s == DURATION);
    CHECK(start->packet_rate_hz == RATE && start->packet_size_bytes == PACKET_SIZE);
}

static void expect_retries(const fixture_t *f, size_t at, const tx_t *originals, size_t count)
{
    CHECK(f->mock.tx_count == at + count);
    for (size_t i = 0; i < count; ++i) {
        size_t matches = 0;
        for (size_t j = at; j < f->mock.tx_count; ++j) {
            const tx_t *tx = &f->mock.tx[j];
            if (same_endpoint(tx->to, originals[i].to)) {
                CHECK(tx->size == originals[i].size);
                CHECK(memcmp(tx->bytes, originals[i].bytes, tx->size) == 0);
                ++matches;
            }
        }
        CHECK(matches == 1);
    }
}

static void expect_result(const server_sta_t *sta, server_endpoint_t endpoint,
                          bool acked, bool has_report, uint64_t generated, uint64_t submitted)
{
    CHECK(same_endpoint(sta->endpoint, endpoint));
    CHECK(sta->registered && sta->synchronized && sta->start_acked == acked);
    CHECK(sta->has_report == has_report);
    if (has_report) {
        CHECK(sta->report.generated == generated && sta->report.submitted == submitted);
    }
}

static void expect_finished_silence(fixture_t *f)
{
    size_t sends = f->mock.tx_count, measurements = f->mock.measurement_count;
    CHECK(server_get_state(&f->server) == SERVER_FINISHED && f->mock.finish_count == 1);
    control(f, a, PROTOCOL_REG_REQ);
    control(f, a, PROTOCOL_PTP_SYNC_DONE);
    control(f, unknown, PROTOCOL_REG_REQ);
    report(f, a, 9, 6);
    ack(f, a, PROTOCOL_START_TEST);
    data(f, a, 0, DATA_HEADER, REAL_CUTOFF - 1, 99, 0);
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_RETRY_TIMEOUT });
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_START_TIME_REACHED });
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_RX_CUTOFF });
    CHECK(f->mock.tx_count == sends && f->mock.measurement_count == measurements);
    CHECK(server_get_state(&f->server) == SERVER_FINISHED && f->mock.finish_count == 1);
}

static void test_one_sta(bool ack_before_start)
{
    fixture_t f;
    init(&f, 1);
    control(&f, wrong_port, PROTOCOL_REG_REQ);
    control(&f, a, PROTOCOL_PTP_SYNC_DONE);
    registry(&f, 0);
    CHECK(f.mock.tx_count == 0 && server_get_state(&f.server) == SERVER_WAITING_FOR_ALL_STA);

    register_sta(&f, a);
    CHECK(server_get_state(&f.server) == SERVER_WAITING_FOR_SYNC);
    const server_sta_t *sta = registry(&f, 1);
    CHECK(sta->registered && same_endpoint(sta->endpoint, a));
    CHECK(!sta->synchronized && !sta->start_acked && !sta->has_report);
    ack(&f, a, PROTOCOL_START_TEST);
    report(&f, a, 0, 0);
    CHECK(f.mock.tx_count == 1 && !sta->start_acked && !sta->has_report);
    size_t at = configure(&f, a, 1);
    expect_start(&f.mock.tx[at], a);
    ++at;

    f.mock.mono_ns = MONO_START - 1;
    ack(&f, wrong_port, PROTOCOL_START_TEST);
    ack(&f, unknown, PROTOCOL_START_TEST);
    ack(&f, a, PROTOCOL_PTP_SYNC_DONE);
    CHECK(!sta->start_acked && server_get_state(&f.server) == SERVER_CONFIGURING);
    if (ack_before_start) {
        ack(&f, a, PROTOCOL_START_TEST);
        CHECK(server_get_state(&f.server) == SERVER_ARMED);
        CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == 0);
    }
    report(&f, a, 9, 6);
    data(&f, a, 0, DATA_HEADER, REAL_START, 10, 0);
    CHECK(!sta->has_report && f.mock.measurement_count == 0 && f.mock.tx_count == at);

    f.mock.mono_ns = MONO_START;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    if (!ack_before_start) {
        CHECK(server_get_state(&f.server) == SERVER_CONFIGURING);
        ack(&f, a, PROTOCOL_START_TEST);
    }
    CHECK(server_get_state(&f.server) == SERVER_RUNNING && sta->start_acked);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == 0);
    ack(&f, a, PROTOCOL_START_TEST);
    CHECK(f.mock.tx_count == at);

    data(&f, unknown, 0, DATA_HEADER, REAL_START, 11, 0);
    data(&f, wrong_port, 0, DATA_HEADER, REAL_START, 11, 0xff);
    data(&f, a, 1, DATA_HEADER, REAL_START, 11, 0);
    data(&f, a, 0, DATA_HEADER - 1, REAL_START, 11, 0);
    data(&f, a, 0, DATA_HEADER + 1, REAL_START, 11, 0);
    data(&f, a, PACKET_SIZE + 1 - DATA_HEADER, PACKET_SIZE + 1, REAL_START, 11, 0);
    data(&f, a, 0, DATA_HEADER, REAL_START - 1, 11, 0);
    data(&f, a, 0, DATA_HEADER, REAL_CUTOFF, 11, 0);
    CHECK(f.mock.measurement_count == 0);
    data(&f, a, 0, DATA_HEADER, REAL_START, 12, 0);
    expect_measurement(&f, 1, a.ipv4, 0, 12, REAL_START, DATA_HEADER);

    f.mock.mono_ns = MONO_END;
    report(&f, unknown, 9, 6);
    report(&f, wrong_port, 9, 6);
    report(&f, a, 6, 9);
    CHECK(f.mock.tx_count == at && !sta->has_report);
    report(&f, a, 9, 6);
    report(&f, a, 9, 6);
    report(&f, a, 8, 6);
    report(&f, a, 9, 7);
    report(&f, a, 9, 10);
    CHECK(f.mock.tx_count == at + 2 && f.mock.finish_count == 0);
    expect_ack(&f, at, a, PROTOCOL_TEST_DONE);
    expect_ack(&f, at + 1, a, PROTOCOL_TEST_DONE);
    expect_result(sta, a, true, true, 9, 6);

    f.mock.mono_ns = MONO_CUTOFF - 1;
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, REAL_CUTOFF - 1, 13, 0xff);
    expect_measurement(&f, 2, a.ipv4, 0xff, 13, REAL_CUTOFF - 1, PACKET_SIZE);
    CHECK(f.mock.finish_count == 0);
    f.mock.mono_ns = MONO_CUTOFF;
    if (ack_before_start) {
        /* An in-window RX timestamp cannot rescue dispatch at cutoff. */
        data(&f, a, 0, DATA_HEADER, REAL_CUTOFF - 1, 14, 0xff);
        CHECK(f.mock.measurement_count == 2);
    } else {
        timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    }
    CHECK(f.mock.result_count == 1);
    expect_result(&f.mock.results[0], a, true, true, 9, 6);
    expect_finished_silence(&f);
}

static void test_multiple_sta_complete(void)
{
    fixture_t f;
    init(&f, 2);
    register_sta(&f, a);
    register_sta(&f, b);
    control(&f, a, PROTOCOL_PTP_SYNC_DONE);
    configure(&f, b, 2);

    ack(&f, b, PROTOCOL_START_TEST);
    CHECK(server_get_state(&f.server) == SERVER_CONFIGURING);
    ack(&f, a, PROTOCOL_START_TEST);
    CHECK(server_get_state(&f.server) == SERVER_ARMED);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == 0);

    f.mock.mono_ns = MONO_START - 1;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_ARMED);
    CHECK(f.mock.deadline[SERVER_TIMER_START] == MONO_START);
    ++f.mock.mono_ns;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    const uint8_t shared_tag = 0x01;
    data(&f, a, 0, DATA_HEADER, REAL_START, 0, shared_tag);
    expect_measurement(&f, 1, a.ipv4, shared_tag, 0, REAL_START, DATA_HEADER);
    data(&f, b, 0, DATA_HEADER, REAL_START, 0, shared_tag);
    expect_measurement(&f, 2, b.ipv4, shared_tag, 0, REAL_START, DATA_HEADER);

    f.mock.mono_ns = MONO_END;
    const size_t at = f.mock.tx_count;
    report(&f, b, 1, 1);
    report(&f, a, 2, 1);
    expect_ack(&f, at, b, PROTOCOL_TEST_DONE);
    expect_ack(&f, at + 1, a, PROTOCOL_TEST_DONE);
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.finish_count == 0 && f.mock.deadline[SERVER_TIMER_RX_CUTOFF] == MONO_CUTOFF);

    f.mock.mono_ns = MONO_CUTOFF;
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.result_count == 2);
    expect_result(&f.mock.results[0], a, true, true, 2, 1);
    expect_result(&f.mock.results[1], b, true, true, 1, 1);
    expect_finished_silence(&f);
}

static void test_multiple_sta(void)
{
    fixture_t f;
    init(&f, 3);
    const server_endpoint_t order[] = { b, c, a };
    register_sta(&f, order[0]);
    register_sta(&f, order[0]);
    const server_sta_t *stations = registry(&f, 1);
    size_t at = f.mock.tx_count;
    control(&f, order[0], PROTOCOL_PTP_SYNC_DONE);
    control(&f, order[0], PROTOCOL_PTP_SYNC_DONE);
    CHECK(f.mock.tx_count == at + 2 && stations[0].synchronized);
    expect_ack(&f, at, order[0], PROTOCOL_PTP_SYNC_DONE);
    expect_ack(&f, at + 1, order[0], PROTOCOL_PTP_SYNC_DONE);
    CHECK(server_get_state(&f.server) == SERVER_WAITING_FOR_ALL_STA);
    register_sta(&f, order[1]);
    register_sta(&f, order[2]);
    registry(&f, 3);
    CHECK(server_get_state(&f.server) == SERVER_WAITING_FOR_SYNC);
    at = f.mock.tx_count;
    control(&f, unknown, PROTOCOL_REG_REQ);
    control(&f, unknown, PROTOCOL_PTP_SYNC_DONE);
    control(&f, wrong_port, PROTOCOL_PTP_SYNC_DONE);
    CHECK(f.mock.tx_count == at);
    control(&f, order[1], PROTOCOL_PTP_SYNC_DONE);
    CHECK(f.mock.tx_count == at + 1 && server_get_state(&f.server) == SERVER_WAITING_FOR_SYNC);
    expect_ack(&f, at, order[1], PROTOCOL_PTP_SYNC_DONE);

    f.mock.start_send_step_ns = SEND_STEP;
    f.mock.fail_start_send = true;
    const tx_t *initial = &f.mock.tx[configure(&f, order[2], 3)];
    const tx_t *by_endpoint[3] = { 0 };
    for (size_t i = 0; i < ARRAY_SIZE(order); ++i) {
        CHECK(same_endpoint(stations[i].endpoint, order[i]));
        CHECK(stations[i].registered && stations[i].synchronized && stations[i].start_pending);
        for (size_t j = 0; j < ARRAY_SIZE(order); ++j) {
            if (same_endpoint(initial[j].to, order[i])) {
                CHECK(!by_endpoint[i]);
                by_endpoint[i] = &initial[j];
            }
        }
        CHECK(by_endpoint[i]);
        expect_start(by_endpoint[i], order[i]);
        CHECK(memcmp(initial[0].bytes, by_endpoint[i]->bytes, PROTOCOL_START_TEST_SIZE) == 0);
    }
    f.mock.start_send_step_ns = 0;
    at = f.mock.tx_count;
    f.mock.mono_ns = MONO_BASE + RETRY - 1;
    timeout(&f, SERVER_TIMER_RETRY, SERVER_EVENT_RETRY_TIMEOUT);
    CHECK(f.mock.tx_count == at && f.mock.deadline[SERVER_TIMER_RETRY] == MONO_BASE + RETRY);
    ++f.mock.mono_ns;
    timeout(&f, SERVER_TIMER_RETRY, SERVER_EVENT_RETRY_TIMEOUT);
    expect_retries(&f, at, initial, 1);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == MONO_BASE + RETRY + SEND_STEP);
    at = f.mock.tx_count;
    f.mock.mono_ns = MONO_BASE + RETRY + SEND_STEP;
    timeout(&f, SERVER_TIMER_RETRY, SERVER_EVENT_RETRY_TIMEOUT);
    expect_retries(&f, at, initial + 1, 1);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == MONO_BASE + RETRY + 2 * SEND_STEP);

    f.mock.fail_start_send = false;
    f.mock.mono_ns = MONO_START;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    at = f.mock.tx_count;
    timeout(&f, SERVER_TIMER_RETRY, SERVER_EVENT_RETRY_TIMEOUT);
    expect_retries(&f, at, initial, 3);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == MONO_START + RETRY);
    CHECK(server_get_state(&f.server) == SERVER_CONFIGURING);

    at = f.mock.tx_count;
    report(&f, order[0], 0, 0); /* No configuration ACK or data from this STA yet. */
    CHECK(f.mock.tx_count == at + 1 && f.mock.measurement_count == 0);
    expect_ack(&f, at, order[0], PROTOCOL_TEST_DONE);
    expect_result(&stations[0], order[0], false, true, 0, 0);
    ack(&f, order[0], PROTOCOL_START_TEST);
    ack(&f, order[1], PROTOCOL_START_TEST);
    CHECK(f.mock.tx_count == at + 1 && server_get_state(&f.server) == SERVER_CONFIGURING);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == MONO_START + RETRY);

    f.mock.mono_ns = MONO_START + RETRY;
    at = f.mock.tx_count;
    timeout(&f, SERVER_TIMER_RETRY, SERVER_EVENT_RETRY_TIMEOUT);
    expect_retries(&f, at, by_endpoint[2], 1);
    CHECK(f.mock.deadline[SERVER_TIMER_RETRY] == 0); /* Next retry would equal cutoff. */
    register_sta(&f, order[0]);
    at = f.mock.tx_count;
    control(&f, order[1], PROTOCOL_PTP_SYNC_DONE);
    report(&f, order[1], 9, 6);
    CHECK(f.mock.tx_count == at + 2);
    expect_ack(&f, at, order[1], PROTOCOL_PTP_SYNC_DONE);
    expect_ack(&f, at + 1, order[1], PROTOCOL_TEST_DONE);

    f.mock.mono_ns = MONO_CUTOFF - 1;
    data(&f, order[2], 1, DATA_HEADER + 1, REAL_CUTOFF - 1, 20, 0x80);
    expect_measurement(&f, 1, order[2].ipv4, 0x80, 20, REAL_CUTOFF - 1, DATA_HEADER + 1);
    data(&f, order[1], 1, DATA_HEADER + 1, REAL_CUTOFF - 1, 21, 0x01);
    expect_measurement(&f, 2, order[1].ipv4, 0x01, 21, REAL_CUTOFF - 1, DATA_HEADER + 1);
    CHECK(server_get_state(&f.server) == SERVER_CONFIGURING && f.mock.finish_count == 0);

    f.mock.mono_ns = MONO_CUTOFF;
    at = f.mock.tx_count;
    ack(&f, order[2], PROTOCOL_START_TEST); /* Too late, even before the cutoff event. */
    CHECK(f.mock.tx_count == at && f.mock.result_count == 3);
    expect_result(&f.mock.results[0], order[0], true, true, 0, 0);
    expect_result(&f.mock.results[1], order[1], true, true, 9, 6);
    expect_result(&f.mock.results[2], order[2], false, false, 0, 0);
    expect_finished_silence(&f);
}

static void test_ptp_sync_dispatch_timing(void)
{
    const uint64_t interval = SECOND / 10;
    fixture_t f;
    enter_running(&f, 1, 0);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == 0);
    size_t at = f.mock.tx_count;
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at);

    enter_running(&f, 1, interval);
    at = f.mock.tx_count;
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == MONO_START + interval);
    f.mock.mono_ns = MONO_START + interval - 1;
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == MONO_START + interval);

    /* A late delivery sends one trigger and schedules from now, never catches up. */
    f.mock.mono_ns = MONO_START + 5 * interval + 1;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at, a);
    CHECK(f.mock.tx_count == at + 1);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == f.mock.mono_ns + interval);
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at + 1);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == f.mock.mono_ns + interval);

    f.mock.mono_ns = MONO_END - interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at + 1, a);
    CHECK(f.mock.tx_count == at + 2);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == 0);
    f.mock.mono_ns = MONO_END;
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at + 2);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);

    /* The RX grace period is not part of the PTP dispatch window. */
    enter_running(&f, 1, 3 * SECOND);
    at = f.mock.tx_count;
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == 0);
    CHECK(f.server.test_end_deadline_ns == MONO_END);
    f.mock.mono_ns = MONO_END;
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at);
    CHECK(f.mock.finish_count == 0 && server_get_state(&f.server) == SERVER_RUNNING);

    f.mock.mono_ns = MONO_CUTOFF;
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    at = f.mock.tx_count;
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == at && f.mock.finish_count == 1);
}

static void test_ptp_sync_round_robin(void)
{
    const uint64_t interval = SECOND / 10;
    fixture_t f;
    enter_running(&f, 3, interval);
    size_t at = f.mock.tx_count;

    f.mock.fail_ptp_sync_send = true;
    f.mock.mono_ns = MONO_START + interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at, a);
    CHECK(f.mock.tx_count == at + 1);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == MONO_START + 2 * interval);

    f.mock.fail_ptp_sync_send = false;
    f.mock.mono_ns = MONO_START + 2 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at + 1, b);
    f.mock.mono_ns = MONO_START + 3 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at + 2, c);
    f.mock.mono_ns = MONO_START + 4 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at + 3, a);

    /* A reported STA is skipped using the live registry; cursor still wraps. */
    f.mock.mono_ns = MONO_START + 4 * interval + 1;
    report(&f, b, 10, 9);
    const size_t after_report = f.mock.tx_count;
    f.mock.mono_ns = MONO_START + 5 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, after_report, c);
    f.mock.mono_ns = MONO_START + 6 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, after_report + 1, a);

    f.mock.mono_ns = MONO_START + 6 * interval + 1;
    report(&f, a, 11, 10);
    report(&f, c, 12, 12);
    const size_t after_reports = f.mock.tx_count;
    f.mock.mono_ns = MONO_START + 7 * interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    CHECK(f.mock.tx_count == after_reports);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == 0);
    dispatch(&f, (server_event_t){ .type = SERVER_EVENT_PTP_SYNC });
    CHECK(f.mock.tx_count == after_reports);
}

static void test_ptp_sync_timer_failure(void)
{
    fixture_t f;
    init_with_interval(&f, 1, SECOND / 10);
    register_sta(&f, a);
    configure(&f, a, 1);
    ack(&f, a, PROTOCOL_START_TEST);
    f.mock.fail_ptp_timer_arm = true;
    f.mock.mono_ns = MONO_START;
    CHECK(server_handle_event(&f.server, &(server_event_t){
        .type = SERVER_EVENT_START_TIME_REACHED
    }) == SERVER_FATAL);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    CHECK(f.mock.tx_count == 3);
}

static void test_ptp_sync_arm_when_ack_enters_running(void)
{
    const uint64_t interval = SECOND / 10;
    fixture_t f;
    init_with_interval(&f, 1, interval);
    register_sta(&f, a);
    configure(&f, a, 1);
    f.mock.mono_ns = MONO_START;
    ack(&f, a, PROTOCOL_START_TEST);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    CHECK(f.mock.deadline[SERVER_TIMER_PTP_SYNC] == MONO_START + interval);
    const size_t at = f.mock.tx_count;
    f.mock.mono_ns += interval;
    timeout(&f, SERVER_TIMER_PTP_SYNC, SERVER_EVENT_PTP_SYNC);
    expect_ptp_sync(&f, at, a);
    CHECK(f.mock.tx_count == at + 1);
}

int main(void)
{
    test_name = "one STA / ACK before start";
    test_one_sta(true);
    test_name = "one STA / ACK at start";
    test_one_sta(false);
    test_name = "multiple STAs / complete experiment";
    test_multiple_sta_complete();
    test_name = "multiple STAs / staggered retries and incomplete results";
    test_multiple_sta();
    test_name = "PTP_SYNC dispatch timing";
    test_ptp_sync_dispatch_timing();
    test_name = "PTP_SYNC round robin";
    test_ptp_sync_round_robin();
    test_name = "PTP_SYNC timer failure";
    test_ptp_sync_timer_failure();
    test_name = "PTP_SYNC ACK transition";
    test_ptp_sync_arm_when_ack_enters_running();
    puts("server tests passed");
    return EXIT_SUCCESS;
}
