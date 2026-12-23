#include "../server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NS_PER_MS UINT64_C(1000000)
#define SECOND UINT64_C(1000000000)
#define MONO_BASE (100 * SECOND)
#define START_DELAY_MS 2000u
#define GRACE (2 * SECOND)
#define MONO_START (MONO_BASE + (uint64_t)START_DELAY_MS * NS_PER_MS)
#define MONO_END (MONO_START + DURATION * SECOND)
#define MONO_CUTOFF (MONO_END + GRACE)
#define RETRY_INTERVAL_MS 50u
#define RETRY_SAFETY_MS 50u
#define MONO_FIRST_RETRY (MONO_BASE + (uint64_t)RETRY_INTERVAL_MS * NS_PER_MS)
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
    bool fail_broadcast_reinit;
    size_t broadcast_count;      /* REINIT (only broadcast under the current protocol). */
    size_t start_unicast_count;  /* START_TEST unicast retries. */
    tx_t last_broadcast;
    tx_t tx[128];
    size_t tx_count;
    uint64_t deadline[SERVER_TIMER_START_RETRY + 1]; /* Zero means disarmed. */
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
    if (size >= 2 && bytes[1] == PROTOCOL_START_TEST) {
        ++m->start_unicast_count;
    }
    return true;
}

static bool send_broadcast(void *context, uint16_t port, const uint8_t *bytes, size_t size)
{
    mock_t *m = context;
    CHECK(port == PROTOCOL_STA_PORT && bytes && size <= sizeof(m->last_broadcast.bytes));
    ++m->broadcast_count;
    m->last_broadcast.size = size;
    memcpy(m->last_broadcast.bytes, bytes, size);
    if (bytes[1] == PROTOCOL_REINIT) {
        return !m->fail_broadcast_reinit;
    }
    return true;
}

static uint64_t monotonic_now(void *context)
{
    return ((mock_t *)context)->mono_ns;
}

static bool timer_arm(void *context, server_timer_t timer, uint64_t deadline)
{
    mock_t *m = context;
    CHECK((size_t)timer < ARRAY_SIZE(m->deadline));
    m->deadline[timer] = deadline;
    return true;
}

static void timer_cancel(void *context, server_timer_t timer)
{
    mock_t *m = context;
    CHECK((size_t)timer < ARRAY_SIZE(m->deadline));
    m->deadline[timer] = 0;
}

static void experiment_finished(void *context, const server_sta_t *stations, size_t count)
{
    mock_t *m = context;
    CHECK(++m->finish_count == 1);
    CHECK(count <= ARRAY_SIZE(m->results));
    memcpy(m->results, stations, count * sizeof(*stations));
    m->result_count = count;
}

static void init(fixture_t *f, size_t count, uint32_t delay_ms)
{
    *f = (fixture_t){ .mock = { .mono_ns = MONO_BASE } };
    const server_ops_t ops = {
        .context = &f->mock, .send_unicast = send_unicast, .send_broadcast = send_broadcast,
        .monotonic_now_ns = monotonic_now,
        .timer_arm = timer_arm, .timer_cancel = timer_cancel,
        .experiment_finished = experiment_finished
    };
    const server_config_t config = {
        .expected_sta_count = count, .start_delay_ms = delay_ms,
        .duration_s = DURATION, .packet_rate_hz = RATE,
        .packet_size_bytes = PACKET_SIZE, .rx_grace_ns = GRACE,
        .start_retry_interval_ms = RETRY_INTERVAL_MS,
        .start_retry_safety_ms = RETRY_SAFETY_MS
    };
    CHECK(server_init(&f->server, &ops, &config, f->storage, ARRAY_SIZE(f->storage)) == SERVER_OK);
    CHECK(server_get_state(&f->server) == SERVER_WAITING_FOR_ALL_STA);
    CHECK(f->mock.broadcast_count == 1 && f->mock.start_unicast_count == 0);
    CHECK(f->mock.tx_count == 0);
    /* The only broadcast is REINIT. */
    CHECK(f->mock.last_broadcast.bytes[1] == PROTOCOL_REINIT);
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
                    size_t size)
{
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_RX_MESSAGE,
                                 .rx = { .message = message, .source = from,
                                         .payload_size = size } });
}

static void control(fixture_t *f, server_endpoint_t from, protocol_message_type_t type)
{
    receive(f, from, (protocol_message_t){ .type = type }, PROTOCOL_HEADER_SIZE);
}

static void ack(fixture_t *f, server_endpoint_t from, protocol_message_type_t type)
{
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_ACK, .body.acked_type = type },
            PROTOCOL_ACK_SIZE);
}

static void report(fixture_t *f, server_endpoint_t from, uint64_t generated, uint64_t submitted)
{
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_TEST_DONE,
                                         .body.test_done = { generated, submitted } },
            PROTOCOL_TEST_DONE_SIZE);
}

static void data(fixture_t *f, server_endpoint_t from, uint16_t padding, size_t size,
                 uint64_t tx_tsf_us, uint32_t seq, uint8_t tag)
{
    size_t sends = f->mock.tx_count;
    receive(f, from, (protocol_message_t){ .type = PROTOCOL_TEST_DATA,
                                         .body.test_data = { padding, seq, tx_tsf_us, tag } },
            size);
    CHECK(f->mock.tx_count == sends);
}

static void expect_ack(const fixture_t *f, size_t at, server_endpoint_t to,
                       protocol_message_type_t type)
{
    CHECK(at < f->mock.tx_count);
    const tx_t *tx = &f->mock.tx[at];
    const uint8_t expected[] = { 3, PROTOCOL_ACK, (uint8_t)type };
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

/* Decode a cached TX frame as a START_TEST and check test parameters. The
 * start_delay_ms field is decremented each retry, so we only assert it's
 * positive and at most the configured maximum. */
static void expect_start_test_tx(const fixture_t *f, size_t at, server_endpoint_t to)
{
    CHECK(at < f->mock.tx_count);
    const tx_t *tx = &f->mock.tx[at];
    CHECK(same_endpoint(tx->to, to) && tx->size == PROTOCOL_START_TEST_SIZE);
    protocol_message_t decoded;
    CHECK(protocol_decode(tx->bytes, tx->size, &decoded));
    CHECK(decoded.type == PROTOCOL_START_TEST);
    const protocol_start_test_t *start = &decoded.body.start_test;
    CHECK(start->duration_s == DURATION && start->packet_rate_hz == RATE &&
          start->packet_size_bytes == PACKET_SIZE);
    CHECK(start->start_delay_ms > 0 && start->start_delay_ms <= START_DELAY_MS);
}

/* Register the final STA; this arms both deadlines and fires the first
 * round-robin START_TEST unicast immediately (to stations[0]). */
static void complete_registration(fixture_t *f, server_endpoint_t last_station)
{
    size_t at = f->mock.tx_count;
    control(f, last_station, PROTOCOL_REG_REQ);
    /* One REG_REQ ACK followed by one START_TEST unicast to stations[0]. */
    CHECK(f->mock.tx_count == at + 2);
    expect_ack(f, at, last_station, PROTOCOL_REG_REQ);
    CHECK(server_get_state(&f->server) == SERVER_ARMED);
    CHECK(f->mock.start_unicast_count == 1);
    expect_start_test_tx(f, at + 1, f->storage[0].endpoint);
    CHECK(f->mock.deadline[SERVER_TIMER_START] == MONO_START);
    CHECK(f->mock.deadline[SERVER_TIMER_RX_CUTOFF] == MONO_CUTOFF);
    CHECK(f->mock.deadline[SERVER_TIMER_START_RETRY] == MONO_FIRST_RETRY);
}

static void expect_result(const server_sta_t *sta, server_endpoint_t endpoint,
                          bool acked, uint64_t received, bool has_report,
                          uint64_t generated, uint64_t submitted)
{
    CHECK(same_endpoint(sta->endpoint, endpoint));
    CHECK(sta->registered && sta->start_acked == acked);
    CHECK(sta->received_count == received && sta->has_report == has_report);
    if (has_report) {
        CHECK(sta->report.generated == generated && sta->report.submitted == submitted);
    }
}

static void expect_finished_silence(fixture_t *f)
{
    size_t sends = f->mock.tx_count;
    size_t broadcasts = f->mock.broadcast_count;
    CHECK(server_get_state(&f->server) == SERVER_FINISHED && f->mock.finish_count == 1);
    control(f, a, PROTOCOL_REG_REQ);
    control(f, unknown, PROTOCOL_REG_REQ);
    report(f, a, 9, 6);
    ack(f, a, PROTOCOL_START_TEST);
    data(f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 99, 0);
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_START_TIME_REACHED });
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_RX_CUTOFF });
    dispatch(f, (server_event_t){ .type = SERVER_EVENT_START_RETRY_TICK });
    CHECK(f->mock.tx_count == sends);
    CHECK(f->mock.broadcast_count == broadcasts);
    for (size_t i = 0; i < f->mock.result_count; ++i) {
        CHECK(f->storage[i].received_count == f->mock.results[i].received_count);
    }
    CHECK(server_get_state(&f->server) == SERVER_FINISHED && f->mock.finish_count == 1);
}

/* Single STA covering registration, ACK timing, data filtering and reports. */
static void test_one_sta(bool ack_before_start)
{
    fixture_t f;
    init(&f, 1, START_DELAY_MS);

    /* Wrong source port is ignored. */
    control(&f, wrong_port, PROTOCOL_REG_REQ);
    registry(&f, 0);
    CHECK(f.mock.tx_count == 0 && server_get_state(&f.server) == SERVER_WAITING_FOR_ALL_STA);
    CHECK(f.mock.start_unicast_count == 0);

    complete_registration(&f, a);
    const server_sta_t *sta = registry(&f, 1);
    CHECK(sta->registered && same_endpoint(sta->endpoint, a));
    CHECK(!sta->start_acked && !sta->has_report && sta->received_count == 0);

    /* Spurious ACKs from wrong peers or wrong types are ignored. */
    size_t at = f.mock.tx_count;
    f.mock.mono_ns = MONO_START - 1;
    ack(&f, wrong_port, PROTOCOL_START_TEST);
    ack(&f, unknown, PROTOCOL_START_TEST);
    ack(&f, a, PROTOCOL_REG_REQ);
    CHECK(!sta->start_acked && server_get_state(&f.server) == SERVER_ARMED);

    if (ack_before_start) {
        ack(&f, a, PROTOCOL_START_TEST);
        CHECK(sta->start_acked);
        /* Last ACK cancels the retry timer. */
        CHECK(f.mock.deadline[SERVER_TIMER_START_RETRY] == 0);
    }

    /* Data arriving in ARMED before nominal start is drained per spec. */
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 1, 0);
    CHECK(sta->received_count == 1);

    f.mock.mono_ns = MONO_START;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    if (!ack_before_start) {
        ack(&f, a, PROTOCOL_START_TEST);
        CHECK(sta->start_acked);
    }
    /* Idempotent re-ACKs do not affect TX count. */
    ack(&f, a, PROTOCOL_START_TEST);
    CHECK(f.mock.tx_count == at);

    data(&f, unknown, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 11, 0);
    data(&f, wrong_port, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 11, 0xff);
    data(&f, a, PACKET_SIZE - DATA_HEADER + 1, PACKET_SIZE, UINT64_C(1), 11, 0);
    data(&f, a, 0, DATA_HEADER - 1, UINT64_C(1), 11, 0);
    data(&f, a, 0, DATA_HEADER + 1, UINT64_C(1), 11, 0);
    data(&f, a, 0, DATA_HEADER, UINT64_C(1), 11, 0);
    data(&f, a, PACKET_SIZE + 1 - DATA_HEADER, PACKET_SIZE + 1, UINT64_C(1), 11, 0);
    CHECK(sta->received_count == 1);
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_MAX, 12, 0);
    CHECK(sta->received_count == 2);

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
    expect_result(sta, a, true, 2, true, 9, 6);

    f.mock.mono_ns = MONO_CUTOFF - 1;
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 13, 0xff);
    CHECK(sta->received_count == 3);
    CHECK(f.mock.finish_count == 0);
    f.mock.mono_ns = MONO_CUTOFF;
    if (ack_before_start) {
        data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 14, 0xff);
        CHECK(sta->received_count == 3);
    } else {
        timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    }
    CHECK(f.mock.result_count == 1);
    expect_result(&f.mock.results[0], a, true, 3, true, 9, 6);
    expect_finished_silence(&f);
}

static void test_multiple_sta_complete(void)
{
    fixture_t f;
    init(&f, 2, START_DELAY_MS);
    register_sta(&f, a);
    complete_registration(&f, b);
    const server_sta_t *stations = registry(&f, 2);

    /* First unicast on registration completion goes to stations[0] (= a). */
    /* Advance time and fire a retry tick; should target the other unacked (b). */
    f.mock.mono_ns = MONO_FIRST_RETRY;
    size_t at = f.mock.tx_count;
    timeout(&f, SERVER_TIMER_START_RETRY, SERVER_EVENT_START_RETRY_TICK);
    CHECK(f.mock.tx_count == at + 1);
    expect_start_test_tx(&f, at, b.ipv4 == stations[0].endpoint.ipv4 ? a : b);

    ack(&f, b, PROTOCOL_START_TEST);
    CHECK(server_get_state(&f.server) == SERVER_ARMED);
    ack(&f, a, PROTOCOL_START_TEST);
    CHECK(server_get_state(&f.server) == SERVER_ARMED);
    /* With all STAs acked, the retry timer is disarmed. */
    CHECK(f.mock.deadline[SERVER_TIMER_START_RETRY] == 0);

    f.mock.mono_ns = MONO_START - 1;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_ARMED);
    CHECK(f.mock.deadline[SERVER_TIMER_START] == MONO_START);
    ++f.mock.mono_ns;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    const uint8_t shared_tag = 0x01;
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 0, shared_tag);
    CHECK(stations[0].received_count == 1 && stations[1].received_count == 0);
    data(&f, b, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 0, shared_tag);
    CHECK(stations[0].received_count == 1 && stations[1].received_count == 1);

    f.mock.mono_ns = MONO_END;
    at = f.mock.tx_count;
    report(&f, b, 1, 1);
    report(&f, a, 2, 1);
    expect_ack(&f, at, b, PROTOCOL_TEST_DONE);
    expect_ack(&f, at + 1, a, PROTOCOL_TEST_DONE);
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.finish_count == 0 && f.mock.deadline[SERVER_TIMER_RX_CUTOFF] == MONO_CUTOFF);

    f.mock.mono_ns = MONO_CUTOFF;
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.result_count == 2);
    expect_result(&f.mock.results[0], a, true, 1, true, 2, 1);
    expect_result(&f.mock.results[1], b, true, 1, true, 1, 1);
    expect_finished_silence(&f);
}

static void test_incomplete_results(void)
{
    /* Three STAs register; one never sends ACK(START_TEST) or data; one sends a
     * final report but no data, one sends data without ACK. */
    fixture_t f;
    init(&f, 3, START_DELAY_MS);
    register_sta(&f, a);
    register_sta(&f, b);
    complete_registration(&f, c);
    const server_sta_t *stations = registry(&f, 3);
    CHECK(stations[0].endpoint.ipv4 == a.ipv4);
    CHECK(stations[1].endpoint.ipv4 == b.ipv4);
    CHECK(stations[2].endpoint.ipv4 == c.ipv4);

    /* a: data but no ACK(START_TEST), no report. */
    data(&f, a, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(1), 1, 0);
    /* b: ACK then report, no data. */
    ack(&f, b, PROTOCOL_START_TEST);
    /* Late register attempt is ignored. */
    size_t at = f.mock.tx_count;
    control(&f, unknown, PROTOCOL_REG_REQ);
    CHECK(f.mock.tx_count == at);
    /* c: ACK and one data. */
    ack(&f, c, PROTOCOL_START_TEST);
    data(&f, c, PACKET_SIZE - DATA_HEADER, PACKET_SIZE, UINT64_C(2), 7, 0x80);

    f.mock.mono_ns = MONO_END;
    report(&f, b, 9, 6);
    report(&f, c, 3, 3);

    f.mock.mono_ns = MONO_CUTOFF;
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.result_count == 3);
    expect_result(&f.mock.results[0], a, false, 1, false, 0, 0);
    expect_result(&f.mock.results[1], b, true,  0, true, 9, 6);
    expect_result(&f.mock.results[2], c, true,  1, true, 3, 3);
    expect_finished_silence(&f);
}

/* Retries stop when the remaining time to the absolute start deadline falls
 * below the safety margin; STAs that never acked stay start_acked=false. */
static void test_retry_stops_at_safety_margin(void)
{
    fixture_t f;
    init(&f, 2, START_DELAY_MS);
    register_sta(&f, a);
    complete_registration(&f, b);

    /* Advance to just inside the safety window from the absolute start. */
    f.mock.mono_ns = MONO_START - (uint64_t)RETRY_SAFETY_MS * NS_PER_MS;
    const size_t tx_before = f.mock.tx_count;
    timeout(&f, SERVER_TIMER_START_RETRY, SERVER_EVENT_START_RETRY_TICK);
    /* No unicast sent, retry timer stays disarmed. */
    CHECK(f.mock.tx_count == tx_before);
    CHECK(f.mock.deadline[SERVER_TIMER_START_RETRY] == 0);

    /* Progress to run anyway; STAs that never acked carry start_acked=false. */
    f.mock.mono_ns = MONO_START;
    timeout(&f, SERVER_TIMER_START, SERVER_EVENT_START_TIME_REACHED);
    CHECK(server_get_state(&f.server) == SERVER_RUNNING);
    f.mock.mono_ns = MONO_CUTOFF;
    timeout(&f, SERVER_TIMER_RX_CUTOFF, SERVER_EVENT_RX_CUTOFF);
    CHECK(f.mock.result_count == 2);
    CHECK(!f.mock.results[0].start_acked && !f.mock.results[1].start_acked);
}

static void test_deadline_overflow(void)
{
    const struct {
        uint32_t delay_ms;
        uint64_t mono_ns;
    } cases[] = {
        { UINT32_MAX, UINT64_MAX - 1000 },
        { START_DELAY_MS, UINT64_MAX - START_DELAY_MS * NS_PER_MS - 100 },
    };
    for (size_t i = 0; i < ARRAY_SIZE(cases); ++i) {
        fixture_t f;
        init(&f, 1, cases[i].delay_ms);
        f.mock.mono_ns = cases[i].mono_ns;
        CHECK(server_handle_event(&f.server, &(server_event_t){
            .type = SERVER_EVENT_RX_MESSAGE,
            .rx = { .message.type = PROTOCOL_REG_REQ, .source = a,
                    .payload_size = PROTOCOL_HEADER_SIZE }
        }) == SERVER_FATAL);
        CHECK(f.mock.start_unicast_count == 0);
    }
}

/* Local submission failure of REINIT in server_init aborts initialization
 * (SERVER_FATAL) without arming timers or emitting any START_TEST. */
static void test_reinit_broadcast_failure(void)
{
    fixture_t f = { .mock = { .mono_ns = MONO_BASE, .fail_broadcast_reinit = true } };
    const server_ops_t ops = {
        .context = &f.mock, .send_unicast = send_unicast, .send_broadcast = send_broadcast,
        .monotonic_now_ns = monotonic_now,
        .timer_arm = timer_arm, .timer_cancel = timer_cancel,
        .experiment_finished = experiment_finished
    };
    const server_config_t config = {
        .expected_sta_count = 1, .start_delay_ms = START_DELAY_MS,
        .duration_s = DURATION, .packet_rate_hz = RATE,
        .packet_size_bytes = PACKET_SIZE, .rx_grace_ns = GRACE,
        .start_retry_interval_ms = RETRY_INTERVAL_MS,
        .start_retry_safety_ms = RETRY_SAFETY_MS
    };
    CHECK(server_init(&f.server, &ops, &config, f.storage, ARRAY_SIZE(f.storage))
          == SERVER_FATAL);
    /* Exactly one broadcast was attempted (the REINIT) and it carried the REINIT id.
     * No START_TEST unicast fired and no timer was armed. */
    CHECK(f.mock.broadcast_count == 1);
    CHECK(f.mock.last_broadcast.bytes[1] == PROTOCOL_REINIT);
    CHECK(f.mock.start_unicast_count == 0);
    for (size_t j = 0; j < ARRAY_SIZE(f.mock.deadline); ++j) {
        CHECK(f.mock.deadline[j] == 0);
    }
}

static void test_init_rejects_invalid_config(void)
{
    server_t s;
    server_sta_t storage[2];
    const server_ops_t ops = {
        .context = NULL, .send_unicast = send_unicast, .send_broadcast = send_broadcast,
        .monotonic_now_ns = monotonic_now,
        .timer_arm = timer_arm, .timer_cancel = timer_cancel,
        .experiment_finished = experiment_finished
    };
    const server_config_t bad[] = {
        { 0, START_DELAY_MS, DURATION, RATE, PACKET_SIZE, GRACE, 0, 0 },
        { 3, START_DELAY_MS, DURATION, RATE, PACKET_SIZE, GRACE, 0, 0 },
        { 1, 0, DURATION, RATE, PACKET_SIZE, GRACE, 0, 0 },
        { 1, START_DELAY_MS, 0, RATE, PACKET_SIZE, GRACE, 0, 0 },
        { 1, START_DELAY_MS, DURATION, 0, PACKET_SIZE, GRACE, 0, 0 },
        { 1, START_DELAY_MS, DURATION, RATE, 16, GRACE, 0, 0 },
    };
    for (size_t i = 0; i < ARRAY_SIZE(bad); ++i) {
        CHECK(server_init(&s, &ops, &bad[i], storage, ARRAY_SIZE(storage)) == SERVER_FATAL);
    }
}

static void test_default_config(void)
{
    const server_config_t cfg = server_default_config();
    CHECK(cfg.start_delay_ms == SERVER_DEFAULT_START_DELAY_MS);
    CHECK(cfg.rx_grace_ns == SERVER_DEFAULT_RX_GRACE_NS);
    CHECK(cfg.start_retry_interval_ms == SERVER_DEFAULT_START_RETRY_INTERVAL_MS);
    CHECK(cfg.start_retry_safety_ms == SERVER_DEFAULT_START_RETRY_SAFETY_MS);
}

int main(void)
{
    test_name = "one STA / ACK before start";
    test_one_sta(true);
    test_name = "one STA / ACK at start";
    test_one_sta(false);
    test_name = "multiple STAs / complete experiment";
    test_multiple_sta_complete();
    test_name = "multiple STAs / incomplete results";
    test_incomplete_results();
    test_name = "retry stops at safety margin";
    test_retry_stops_at_safety_margin();
    test_name = "REINIT broadcast failure aborts init";
    test_reinit_broadcast_failure();
    test_name = "deadline overflow";
    test_deadline_overflow();
    test_name = "init rejects invalid config";
    test_init_rejects_invalid_config();
    test_name = "default config";
    test_default_config();
    puts("server tests passed");
    return EXIT_SUCCESS;
}
