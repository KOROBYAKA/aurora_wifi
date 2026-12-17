#include "../client.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECOND UINT64_C(1000000000)
#define MONO_BASE (UINT64_C(100) * SECOND)
#define SYNC_BASE INT64_C(1700000000000000000)
#define RETRY_PERIOD (2 * SECOND)
#define START_DEADLINE (MONO_BASE + 5 * SECOND)
#define END_DEADLINE (START_DEADLINE + 3 * SECOND)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static const client_endpoint_t server = { UINT32_C(0xc0000201), 8080 };
static const client_endpoint_t wrong_sources[] = {
    { UINT32_C(0xc0000202), 8080 },
    { UINT32_C(0xc0000201), 5050 },
};
static const protocol_start_test_t config = { SYNC_BASE + 5000000000LL, 3, 1000, 256 };
static const uint8_t reg_req[] = { 2, 0x01 };
static const uint8_t ptp_sync_done[] = { 2, 0x04 };
static const uint8_t ack_start[] = { 2, 0x02, 0x06 };
static const uint8_t test_done[] = {
    2, 0x09, 0, 0, 0, 0, 0, 0, 2, 1, 0, 0, 0, 0, 0, 0, 1, 0xff
};
static const uint8_t zero_done[] = { 2, 0x09, 0, 0, 0, 0, 0, 0, 0, 0,
                                     0, 0, 0, 0, 0, 0, 0, 0 };

static const char *test_name;
static const char *scenario;

static void fail_at(int line, const char *message)
{
    fprintf(stderr, "test_client.c:%d: %s%s%s: %s\n", line, test_name,
            scenario ? " / " : "", scenario ? scenario : "", message);
    exit(EXIT_FAILURE);
}

#define CHECK(expr) do { if (!(expr)) fail_at(__LINE__, #expr); } while (0)

typedef enum {
    NETWORK, TX, PTP, RESYNC, ARM, CANCEL, CONFIGURE, START, STOP, RESET
} call_kind_t;

static const char *const call_names[] = {
    "network_init", "send_control", "ptp_start", "ptp_resync", "timer_arm",
    "timer_cancel", "generator_configure", "generator_start", "generator_stop",
    "reset_services"
};

typedef struct {
    call_kind_t kind;
    union {
        struct {
            client_endpoint_t to;
            size_t size;
            uint8_t bytes[PROTOCOL_TEST_DONE_SIZE];
        } tx;
        struct {
            client_timer_t kind;
            uint64_t deadline;
        } timer;
        struct {
            protocol_start_test_t config;
            uint64_t end_deadline;
        } generator;
    } data;
} call_t;

typedef struct {
    uint64_t mono_ns;
    int64_t sync_ns;
    bool sync_available;
    bool network_ok;
    bool send_ok;
    bool ptp_ok;
    unsigned ptp_resync_count;
    bool start_ok;
    bool stop_ok;
    bool reset_ok;
    client_configure_result_t configure_result;
    uint16_t max_packet_size;
    unsigned fail_arm_in;
    uint64_t configure_elapsed_ns;
    uint64_t arm_elapsed_ns;
    size_t count;
    call_t calls[128];
} mock_t;

typedef struct {
    client_t client;
    mock_t mock;
    bool live;
} fixture_t;

static call_t *record(mock_t *m, call_kind_t kind)
{
    CHECK(m->count < ARRAY_SIZE(m->calls));
    call_t *call = &m->calls[m->count++];
    call->kind = kind;
    return call;
}

static bool network_init(void *context)
{
    mock_t *m = context;
    record(m, NETWORK);
    return m->network_ok;
}

static bool send_control(void *context, client_endpoint_t to,
                         const uint8_t *bytes, size_t size)
{
    mock_t *m = context;
    call_t *call = record(m, TX);
    CHECK(bytes != NULL && size <= sizeof(call->data.tx.bytes));
    call->data.tx.to = to;
    call->data.tx.size = size;
    memcpy(call->data.tx.bytes, bytes, size);
    return m->send_ok;
}

static bool ptp_start(void *context)
{
    mock_t *m = context;
    record(m, PTP);
    return m->ptp_ok;
}

static void ptp_resync(void *context)
{
    mock_t *m = context;
    ++m->ptp_resync_count;
    record(m, RESYNC);
}

static uint64_t monotonic_now(void *context)
{
    return ((mock_t *)context)->mono_ns;
}

static bool synchronized_now(void *context, int64_t *now)
{
    mock_t *m = context;
    if (!m->sync_available) {
        return false;
    }
    *now = m->sync_ns;
    return true;
}

static void advance_clocks(mock_t *m, uint64_t elapsed)
{
    m->mono_ns += elapsed;
    m->sync_ns += (int64_t)elapsed;
}

static bool timer_arm(void *context, client_timer_t kind, uint64_t deadline)
{
    mock_t *m = context;
    call_t *call = record(m, ARM);
    call->data.timer.kind = kind;
    call->data.timer.deadline = deadline;
    advance_clocks(m, m->arm_elapsed_ns);
    return m->fail_arm_in == 0 || --m->fail_arm_in != 0;
}

static void timer_cancel(void *context, client_timer_t kind)
{
    record(context, CANCEL)->data.timer.kind = kind;
}

static client_configure_result_t generator_configure(void *context,
                                                       const protocol_start_test_t *cfg)
{
    mock_t *m = context;
    record(m, CONFIGURE)->data.generator.config = *cfg;
    advance_clocks(m, m->configure_elapsed_ns);
    return cfg->packet_size_bytes > m->max_packet_size ? CLIENT_CONFIG_UNSUPPORTED
                                                     : m->configure_result;
}

static bool generator_start(void *context, const protocol_start_test_t *cfg,
                            uint64_t end_deadline)
{
    mock_t *m = context;
    call_t *call = record(m, START);
    call->data.generator.config = *cfg;
    call->data.generator.end_deadline = end_deadline;
    return m->start_ok;
}

static bool generator_stop(void *context)
{
    mock_t *m = context;
    record(m, STOP);
    return m->stop_ok;
}

static bool reset_services(void *context)
{
    mock_t *m = context;
    record(m, RESET);
    return m->reset_ok;
}

static const call_t *expect_call(const fixture_t *f, size_t index, call_kind_t kind,
                                 int line)
{
    if (index >= f->mock.count || f->mock.calls[index].kind != kind) {
        char message[128];
        snprintf(message, sizeof(message), "call %zu: expected %s, got %s", index,
                 call_names[kind], index < f->mock.count
                                        ? call_names[f->mock.calls[index].kind] : "no call");
        fail_at(line, message);
    }
    return &f->mock.calls[index];
}

static void expect_calls(const fixture_t *f, size_t from, const call_kind_t *kinds,
                          size_t count, int line)
{
    for (size_t i = 0; i < count; ++i) {
        expect_call(f, from + i, kinds[i], line);
    }
    if (f->mock.count > from + count) {
        char message[128];
        snprintf(message, sizeof(message), "unexpected call %zu: %s", from + count,
                 call_names[f->mock.calls[from + count].kind]);
        fail_at(line, message);
    }
}

#define CALLS(f, from, ...) do { \
    const call_kind_t kinds[] = { __VA_ARGS__ }; \
    expect_calls((f), (from), kinds, ARRAY_SIZE(kinds), __LINE__); \
} while (0)
#define NO_CALLS(f, from) expect_calls((f), (from), NULL, 0, __LINE__)
#define CALL(f, at, kind) expect_call((f), (at), (kind), __LINE__)

static void expect_tx(const fixture_t *f, size_t at, const uint8_t *bytes,
                      size_t size, int line)
{
    const call_t *call = expect_call(f, at, TX, line);
    char message[128];
    if (call->data.tx.to.ipv4 != server.ipv4 || call->data.tx.to.port != server.port) {
        snprintf(message, sizeof(message), "TX %zu: unexpected destination %08" PRIx32 ":%u",
                 at, call->data.tx.to.ipv4, (unsigned)call->data.tx.to.port);
        fail_at(line, message);
    }
    if (call->data.tx.size != size) {
        snprintf(message, sizeof(message), "TX %zu: expected %zu bytes, got %zu",
                 at, size, call->data.tx.size);
        fail_at(line, message);
    }
    for (size_t i = 0; i < size; ++i) {
        if (call->data.tx.bytes[i] != bytes[i]) {
            snprintf(message, sizeof(message), "TX %zu byte %zu: expected 0x%02x, got 0x%02x",
                     at, i, (unsigned)bytes[i], (unsigned)call->data.tx.bytes[i]);
            fail_at(line, message);
        }
    }
}

#define TX_IS(f, at, bytes) expect_tx((f), (at), (bytes), sizeof(bytes), __LINE__)

static void expect_arm(const fixture_t *f, size_t at, client_timer_t kind,
                       uint64_t deadline, int line)
{
    const call_t *call = expect_call(f, at, ARM, line);
    if (call->data.timer.kind != kind || call->data.timer.deadline != deadline) {
        char message[160];
        snprintf(message, sizeof(message), "arm %zu: expected timer %d at %" PRIu64
                 ", got timer %d at %" PRIu64, at, (int)kind, deadline,
                 (int)call->data.timer.kind, call->data.timer.deadline);
        fail_at(line, message);
    }
}

#define ARM_IS(f, at, timer, deadline) expect_arm((f), (at), (timer), (deadline), __LINE__)

static void expect_config(const protocol_start_test_t *actual,
                          const protocol_start_test_t *expected)
{
    CHECK(actual->start_time_ns == expected->start_time_ns);
    CHECK(actual->duration_s == expected->duration_s);
    CHECK(actual->packet_rate_hz == expected->packet_rate_hz);
    CHECK(actual->packet_size_bytes == expected->packet_size_bytes);
}

static void expect_state(const fixture_t *f, client_protocol_state_t expected, int line)
{
    CHECK(f->live);
    client_protocol_state_t actual = client_get_protocol_state(&f->client);
    if (actual != expected) {
        char message[80];
        snprintf(message, sizeof(message), "expected protocol state %d, got %d",
                 (int)expected, (int)actual);
        fail_at(line, message);
    }
}

#define STATE(f, expected) expect_state((f), (expected), __LINE__)

static void expect_status(fixture_t *f, client_status_t actual, client_status_t expected,
                          int line)
{
    f->live = actual == CLIENT_OK;
    if (actual != expected) {
        char message[80];
        snprintf(message, sizeof(message), "expected client status %d, got %d",
                 (int)expected, (int)actual);
        fail_at(line, message);
    }
}

static void boot_with_resync(fixture_t *f, bool network_ok, bool enable_ptp_resync)
{
    *f = (fixture_t){ .mock = {
        .mono_ns = MONO_BASE, .sync_ns = SYNC_BASE, .sync_available = true,
        .network_ok = network_ok, .send_ok = true, .ptp_ok = true, .start_ok = true,
        .stop_ok = true, .reset_ok = true, .configure_result = CLIENT_CONFIGURED,
        .max_packet_size = 1500,
    } };
    const client_ops_t ops = {
        .context = &f->mock, .network_init = network_init, .send_control = send_control,
        .ptp_start = ptp_start,
        .ptp_resync = enable_ptp_resync ? ptp_resync : NULL,
        .monotonic_now_ns = monotonic_now,
        .synchronized_now_ns = synchronized_now, .timer_arm = timer_arm,
        .timer_cancel = timer_cancel, .generator_configure = generator_configure,
        .generator_start = generator_start, .generator_stop = generator_stop,
        .reset_services = reset_services,
    };
    expect_status(f, client_init(&f->client, &ops, server.ipv4),
                  network_ok ? CLIENT_OK : CLIENT_FATAL, __LINE__);
    CALLS(f, 0, NETWORK);
    if (network_ok) {
        STATE(f, CLIENT_PROTOCOL_IDLE);
    }
}

static void boot(fixture_t *f, bool network_ok)
{
    boot_with_resync(f, network_ok, true);
}

static void dispatch(fixture_t *f, client_event_t event, client_status_t expected, int line)
{
    CHECK(f->live);
    expect_status(f, client_handle_event(&f->client, &event), expected, line);
}

#define EVENT_RESULT(f, kind, status) \
    dispatch((f), (client_event_t){ .type = (kind) }, (status), __LINE__)
#define EVENT(f, kind) EVENT_RESULT((f), (kind), CLIENT_OK)

static void rx(fixture_t *f, client_endpoint_t source, protocol_message_t message,
               client_status_t expected, int line)
{
    dispatch(f, (client_event_t){
        .type = CLIENT_EVENT_RX_MESSAGE, .data.rx = { message, source },
    }, expected, line);
}

static protocol_message_t ack(protocol_message_type_t type)
{
    return (protocol_message_t){ .type = PROTOCOL_ACK, .body.acked_type = type };
}

static protocol_message_t start_message(protocol_start_test_t cfg)
{
    return (protocol_message_t){ .type = PROTOCOL_START_TEST, .body.start_test = cfg };
}

static const protocol_message_t ptp_sync = { .type = PROTOCOL_PTP_SYNC };
static const protocol_message_t reinit = { .type = PROTOCOL_REINIT };

#define RX_FROM(f, from, message) rx((f), (from), (message), CLIENT_OK, __LINE__)
#define RX(f, message) RX_FROM((f), server, (message))
#define RX_FATAL(f, message) rx((f), server, (message), CLIENT_FATAL, __LINE__)
#define DONE(f, generated, submitted, status) \
    dispatch((f), (client_event_t){ .type = CLIENT_EVENT_GENERATOR_DONE, \
             .data.final_counters = { (generated), (submitted) } }, (status), __LINE__)

static void at_time(fixture_t *f, uint64_t now, client_event_type_t type,
                    client_status_t expected, int line)
{
    CHECK(now >= f->mock.mono_ns);
    f->mock.mono_ns = now;
    dispatch(f, (client_event_t){ .type = type }, expected, line);
}

#define AT(f, time, type) at_time((f), (time), (type), CLIENT_OK, __LINE__)

static void check_retry_cancel(const fixture_t *f, size_t at)
{
    CHECK(CALL(f, at, CANCEL)->data.timer.kind == CLIENT_TIMER_RETRY);
}

static void register_client(fixture_t *f)
{
    size_t at = f->mock.count;
    EVENT(f, CLIENT_EVENT_NETWORK_READY);
    CALLS(f, at, TX, ARM);
    TX_IS(f, at, reg_req);
    ARM_IS(f, at + 1, CLIENT_TIMER_RETRY, f->mock.mono_ns + RETRY_PERIOD);
    STATE(f, CLIENT_PROTOCOL_REGISTERING);
    at = f->mock.count;
    RX(f, ack(PROTOCOL_REG_REQ));
    CALLS(f, at, CANCEL, PTP);
    check_retry_cancel(f, at);
    STATE(f, CLIENT_PROTOCOL_SYNCHRONIZING);
}

static void finish_sync(fixture_t *f)
{
    size_t at = f->mock.count;
    EVENT(f, CLIENT_EVENT_PTP_READY);
    CALLS(f, at, TX, ARM);
    TX_IS(f, at, ptp_sync_done);
    ARM_IS(f, at + 1, CLIENT_TIMER_RETRY, f->mock.mono_ns + RETRY_PERIOD);
    STATE(f, CLIENT_PROTOCOL_SYNCHRONIZING);
    at = f->mock.count;
    RX(f, ack(PROTOCOL_PTP_SYNC_DONE));
    CALLS(f, at, CANCEL);
    check_retry_cancel(f, at);
    STATE(f, CLIENT_PROTOCOL_READY);
}

static void ready(fixture_t *f)
{
    boot(f, true);
    register_client(f);
    finish_sync(f);
}

static void arm_test(fixture_t *f, protocol_start_test_t cfg, uint64_t start,
                     uint64_t end)
{
    size_t at = f->mock.count;
    RX(f, start_message(cfg));
    CALLS(f, at, CONFIGURE, ARM, ARM, TX);
    expect_config(&f->mock.calls[at].data.generator.config, &cfg);
    bool start_first = f->mock.calls[at + 1].data.timer.kind == CLIENT_TIMER_START;
    ARM_IS(f, at + (start_first ? 1 : 2), CLIENT_TIMER_START, start);
    ARM_IS(f, at + (start_first ? 2 : 1), CLIENT_TIMER_END, end);
    TX_IS(f, at + 3, ack_start);
    STATE(f, CLIENT_PROTOCOL_ARMED);
}

static void start_generator(fixture_t *f, uint64_t now)
{
    size_t at = f->mock.count;
    AT(f, now, CLIENT_EVENT_START_TIME_REACHED);
    CALLS(f, at, START);
    expect_config(&f->mock.calls[at].data.generator.config, &config);
    CHECK(f->mock.calls[at].data.generator.end_deadline == END_DEADLINE);
    STATE(f, CLIENT_PROTOCOL_RUNNING);
}

static void check_finalization(const fixture_t *f, size_t at)
{
    CALLS(f, at, CANCEL, CANCEL, STOP);
    client_timer_t first = f->mock.calls[at].data.timer.kind;
    client_timer_t second = f->mock.calls[at + 1].data.timer.kind;
    CHECK((first == CLIENT_TIMER_START && second == CLIENT_TIMER_END) ||
          (first == CLIENT_TIMER_END && second == CLIENT_TIMER_START));
}

static void end_test(fixture_t *f, client_event_type_t timer, uint64_t now)
{
    size_t at = f->mock.count;
    AT(f, now, timer);
    check_finalization(f, at);
    STATE(f, CLIENT_PROTOCOL_FINISHED);
}

static void duplicate_start(fixture_t *f)
{
    size_t at = f->mock.count;
    RX(f, start_message(config));
    CALLS(f, at, TX);
    TX_IS(f, at, ack_start);
}

static void normal_lifecycle(void)
{
    fixture_t f;
    ready(&f);
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    duplicate_start(&f);
    STATE(&f, CLIENT_PROTOCOL_ARMED);

    size_t at = f.mock.count;
    AT(&f, START_DEADLINE - 1, CLIENT_EVENT_START_TIME_REACHED);
    CALLS(&f, at, ARM);
    ARM_IS(&f, at, CLIENT_TIMER_START, START_DEADLINE);
    at = f.mock.count;
    AT(&f, START_DEADLINE, CLIENT_EVENT_TEST_TIMEOUT);
    CALLS(&f, at, ARM);
    ARM_IS(&f, at, CLIENT_TIMER_END, END_DEADLINE);
    STATE(&f, CLIENT_PROTOCOL_ARMED);

    /* A PTP correction after arming cannot move the monotonic window. */
    f.mock.sync_ns -= INT64_C(20000000000);
    start_generator(&f, START_DEADLINE + 1);
    f.mock.sync_available = false;
    duplicate_start(&f);
    STATE(&f, CLIENT_PROTOCOL_RUNNING);
    at = f.mock.count;
    EVENT(&f, CLIENT_EVENT_START_TIME_REACHED);
    DONE(&f, 513, 511, CLIENT_OK);
    NO_CALLS(&f, at);
    at = f.mock.count;
    AT(&f, END_DEADLINE - 1, CLIENT_EVENT_TEST_TIMEOUT);
    CALLS(&f, at, ARM);
    ARM_IS(&f, at, CLIENT_TIMER_END, END_DEADLINE);
    STATE(&f, CLIENT_PROTOCOL_RUNNING);

    end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
    duplicate_start(&f);
    at = f.mock.count;
    EVENT(&f, CLIENT_EVENT_TEST_TIMEOUT);
    EVENT(&f, CLIENT_EVENT_START_TIME_REACHED);
    EVENT(&f, CLIENT_EVENT_RETRY_TIMEOUT);
    RX(&f, ack(PROTOCOL_TEST_DONE));
    NO_CALLS(&f, at);
    DONE(&f, 513, 511, CLIENT_OK);
    CALLS(&f, at, TX, ARM);
    TX_IS(&f, at, test_done);
    ARM_IS(&f, at + 1, CLIENT_TIMER_RETRY, END_DEADLINE + RETRY_PERIOD);
    STATE(&f, CLIENT_PROTOCOL_FINISHED);
    duplicate_start(&f);
    at = f.mock.count;
    RX(&f, ack(PROTOCOL_TEST_DONE));
    CALLS(&f, at, CANCEL);
    check_retry_cancel(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);
    duplicate_start(&f);
    STATE(&f, CLIENT_PROTOCOL_READY);
}

static void ptp_resync_dispatch(void)
{
    fixture_t f;
    boot(&f, true);
    size_t at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_IDLE);

    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_REGISTERING);

    RX(&f, ack(PROTOCOL_REG_REQ));
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_SYNCHRONIZING);

    EVENT(&f, CLIENT_EVENT_PTP_READY);
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_SYNCHRONIZING);

    RX(&f, ack(PROTOCOL_PTP_SYNC_DONE));
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);

    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_ARMED);
    start_generator(&f, START_DEADLINE);

    for (size_t i = 0; i < ARRAY_SIZE(wrong_sources); ++i) {
        at = f.mock.count;
        RX_FROM(&f, wrong_sources[i], ptp_sync);
        NO_CALLS(&f, at);
        CHECK(f.mock.ptp_resync_count == 0);
    }

    const uint64_t original_start = f.client.lifecycle.start_deadline_ns;
    const uint64_t original_end = f.client.lifecycle.end_deadline_ns;
    const protocol_start_test_t original_config = f.client.lifecycle.config;
    at = f.mock.count;
    for (unsigned i = 0; i < 3; ++i) {
        RX(&f, ptp_sync);
        CHECK(f.mock.ptp_resync_count == i + 1);
    }
    CALLS(&f, at, RESYNC, RESYNC, RESYNC);
    STATE(&f, CLIENT_PROTOCOL_RUNNING);
    CHECK(f.client.lifecycle.test_accepted);
    CHECK(f.client.lifecycle.generator_started);
    CHECK(f.client.lifecycle.start_deadline_ns == original_start);
    CHECK(f.client.lifecycle.end_deadline_ns == original_end);
    expect_config(&f.client.lifecycle.config, &original_config);

    f.mock.mono_ns = END_DEADLINE;
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    CHECK(f.mock.ptp_resync_count == 3);
    STATE(&f, CLIENT_PROTOCOL_RUNNING);

    end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_FINISHED);
    DONE(&f, 513, 511, CLIENT_OK);
    at = f.mock.count;
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_FINISHED);
    CHECK(f.mock.ptp_resync_count == 3);

    boot_with_resync(&f, true, false);
    register_client(&f);
    finish_sync(&f);
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    start_generator(&f, START_DEADLINE);
    at = f.mock.count;
    RX(&f, ptp_sync);
    RX(&f, ptp_sync);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_RUNNING);
    CHECK(f.mock.ptp_resync_count == 0);
}

static void reliable_exchanges(void)
{
    static const struct {
        const char *name;
        protocol_message_type_t type;
        const uint8_t *bytes;
        size_t size;
        client_protocol_state_t waiting;
        client_protocol_state_t after_ack;
    } cases[] = {
        { "REG_REQ", PROTOCOL_REG_REQ, reg_req, sizeof(reg_req),
          CLIENT_PROTOCOL_REGISTERING, CLIENT_PROTOCOL_SYNCHRONIZING },
        { "PTP_SYNC_DONE", PROTOCOL_PTP_SYNC_DONE, ptp_sync_done, sizeof(ptp_sync_done),
          CLIENT_PROTOCOL_SYNCHRONIZING, CLIENT_PROTOCOL_READY },
        { "TEST_DONE", PROTOCOL_TEST_DONE, test_done, sizeof(test_done),
          CLIENT_PROTOCOL_FINISHED, CLIENT_PROTOCOL_READY },
    };
    for (size_t i = 0; i < ARRAY_SIZE(cases); ++i) {
        scenario = cases[i].name;
        fixture_t f;
        boot(&f, true);
        if (cases[i].type != PROTOCOL_REG_REQ) {
            register_client(&f);
        }
        if (cases[i].type == PROTOCOL_TEST_DONE) {
            finish_sync(&f);
            arm_test(&f, config, START_DEADLINE, END_DEADLINE);
            start_generator(&f, START_DEADLINE);
            end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
        }

        size_t at = f.mock.count;
        f.mock.send_ok = false;
        switch (cases[i].type) {
        case PROTOCOL_REG_REQ: EVENT(&f, CLIENT_EVENT_NETWORK_READY); break;
        case PROTOCOL_PTP_SYNC_DONE: EVENT(&f, CLIENT_EVENT_PTP_READY); break;
        case PROTOCOL_TEST_DONE: DONE(&f, 513, 511, CLIENT_OK); break;
        case PROTOCOL_ACK:
        case PROTOCOL_PTP_SYNC:
        case PROTOCOL_START_TEST:
        case PROTOCOL_TEST_DATA:
        case PROTOCOL_REINIT:
            CHECK(false);
            break;
        }
        uint64_t first_deadline = f.mock.mono_ns + RETRY_PERIOD;
        CALLS(&f, at, TX, ARM);
        expect_tx(&f, at, cases[i].bytes, cases[i].size, __LINE__);
        ARM_IS(&f, at + 1, CLIENT_TIMER_RETRY, first_deadline);
        STATE(&f, cases[i].waiting);
        const call_t *initial = &f.mock.calls[at];

        at = f.mock.count;
        RX(&f, ack(cases[(i + 1) % ARRAY_SIZE(cases)].type));
        if (cases[i].type == PROTOCOL_TEST_DONE) {
            DONE(&f, 1, 1, CLIENT_OK);
        }
        NO_CALLS(&f, at);
        STATE(&f, cases[i].waiting);
        AT(&f, first_deadline - 1, CLIENT_EVENT_RETRY_TIMEOUT);
        CALLS(&f, at, ARM);
        ARM_IS(&f, at, CLIENT_TIMER_RETRY, first_deadline);

        const uint64_t retry_times[] = { first_deadline, first_deadline + 7 * SECOND,
                                         first_deadline + 9 * SECOND };
        for (size_t j = 0; j < ARRAY_SIZE(retry_times); ++j) {
            at = f.mock.count;
            f.mock.send_ok = j != 0; /* The first retry fails locally as well. */
            AT(&f, retry_times[j], CLIENT_EVENT_RETRY_TIMEOUT);
            CALLS(&f, at, TX, ARM);
            expect_tx(&f, at, initial->data.tx.bytes, initial->data.tx.size, __LINE__);
            ARM_IS(&f, at + 1, CLIENT_TIMER_RETRY, retry_times[j] + RETRY_PERIOD);
            STATE(&f, cases[i].waiting);
            if (j == 1) {
                /* A second hint at the late delivery time must not catch up. */
                at = f.mock.count;
                EVENT(&f, CLIENT_EVENT_RETRY_TIMEOUT);
                CALLS(&f, at, ARM);
                ARM_IS(&f, at, CLIENT_TIMER_RETRY, retry_times[j] + RETRY_PERIOD);
            }
        }
        at = f.mock.count;
        RX(&f, ack(cases[i].type));
        if (cases[i].type == PROTOCOL_REG_REQ) {
            CALLS(&f, at, CANCEL, PTP);
        } else {
            CALLS(&f, at, CANCEL);
        }
        check_retry_cancel(&f, at);
        STATE(&f, cases[i].after_ack);
        at = f.mock.count;
        AT(&f, retry_times[2] + RETRY_PERIOD, CLIENT_EVENT_RETRY_TIMEOUT);
        RX(&f, ack(cases[i].type));
        NO_CALLS(&f, at);
    }
}

static void rejects_invalid_and_out_of_state(void)
{
    fixture_t f;
    boot(&f, true);
    size_t at = f.mock.count;
    EVENT(&f, CLIENT_EVENT_PTP_READY);
    RX(&f, start_message(config));
    DONE(&f, 0, 0, CLIENT_OK);
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_IDLE);

    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    at = f.mock.count;
    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    EVENT(&f, CLIENT_EVENT_PTP_READY);
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_REGISTERING);
    RX(&f, ack(PROTOCOL_REG_REQ));
    at = f.mock.count;
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    EVENT(&f, CLIENT_EVENT_PTP_READY);
    at = f.mock.count;
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    RX(&f, ack(PROTOCOL_PTP_SYNC_DONE));
    STATE(&f, CLIENT_PROTOCOL_READY);

    at = f.mock.count;
    EVENT(&f, CLIENT_EVENT_TEST_TIMEOUT);
    EVENT(&f, CLIENT_EVENT_START_TIME_REACHED);
    DONE(&f, 0, 0, CLIENT_OK);
    RX(&f, (protocol_message_t){ .type = PROTOCOL_TEST_DATA });
    RX(&f, (protocol_message_t){ .type = (protocol_message_type_t)0x0a });
    RX(&f, ack(PROTOCOL_START_TEST));
    NO_CALLS(&f, at);

    const protocol_start_test_t invalid[] = {
        { config.start_time_ns, 0, 1000, 256 },
        { config.start_time_ns, 3, 0, 256 },
        { config.start_time_ns, 3, 1000, 16 },
        { config.start_time_ns, 3, 1000, 65508 },
        { SYNC_BASE, 3, 1000, 256 },
        { SYNC_BASE - 1, 3, 1000, 256 },
    };
    for (size_t i = 0; i < ARRAY_SIZE(invalid); ++i) {
        RX(&f, start_message(invalid[i]));
        NO_CALLS(&f, at);
        STATE(&f, CLIENT_PROTOCOL_READY);
    }
    f.mock.sync_available = false;
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    f.mock.sync_available = true;

    protocol_start_test_t unsupported = config;
    unsupported.packet_size_bytes = 1501;
    RX(&f, start_message(unsupported));
    CALLS(&f, at, CONFIGURE);
    expect_config(&f.mock.calls[at].data.generator.config, &unsupported);
    STATE(&f, CLIENT_PROTOCOL_READY);

    /* A failed ACK submission must not undo the committed test. */
    f.mock.send_ok = false;
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    f.mock.send_ok = true;
    duplicate_start(&f);
    const protocol_start_test_t different[] = {
        { config.start_time_ns + 1, 3, 1000, 256 },
        { config.start_time_ns, 4, 1000, 256 },
        { config.start_time_ns, 3, 1001, 256 },
        { config.start_time_ns, 3, 1000, 257 },
    };
    at = f.mock.count;
    for (size_t i = 0; i < ARRAY_SIZE(different); ++i) {
        RX(&f, start_message(different[i]));
        NO_CALLS(&f, at);
        STATE(&f, CLIENT_PROTOCOL_ARMED);
    }
    start_generator(&f, END_DEADLINE - 1);
    end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
    DONE(&f, 0, 0, CLIENT_OK);
    RX(&f, ack(PROTOCOL_TEST_DONE));
    STATE(&f, CLIENT_PROTOCOL_READY);

    at = f.mock.count;
    protocol_start_test_t new_future = config;
    new_future.start_time_ns = SYNC_BASE + INT64_C(20000000000);
    RX(&f, start_message(new_future));
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);
}

static void rejects_deadline_overflow(void)
{
    fixture_t f;
    ready(&f);
    size_t at = f.mock.count;
    scenario = "end deadline overflow";
    f.mock.mono_ns = UINT64_MAX - 6 * SECOND;
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);
    scenario = "start deadline overflow";
    f.mock.mono_ns = UINT64_MAX - 4 * SECOND;
    RX(&f, start_message(config));
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);
    scenario = "overflow across signed clock range";
    f.mock.sync_ns = INT64_MIN;
    protocol_start_test_t far_future = config;
    far_future.start_time_ns = INT64_MAX;
    RX(&f, start_message(far_future));
    NO_CALLS(&f, at);
    STATE(&f, CLIENT_PROTOCOL_READY);
}

static void elapsed_window_both_orders(void)
{
    const client_event_type_t timers[] = { CLIENT_EVENT_START_TIME_REACHED,
                                          CLIENT_EVENT_TEST_TIMEOUT };
    for (size_t i = 0; i < ARRAY_SIZE(timers); ++i) {
        scenario = i == 0 ? "start hint first at end" : "end hint first after end";
        fixture_t f;
        ready(&f);
        arm_test(&f, config, START_DEADLINE, END_DEADLINE);
        end_test(&f, timers[i], END_DEADLINE + i);
        size_t at = f.mock.count;
        EVENT(&f, timers[1 - i]);
        EVENT(&f, timers[i]);
        NO_CALLS(&f, at);
        DONE(&f, 0, 0, CLIENT_OK);
        CALLS(&f, at, TX, ARM);
        TX_IS(&f, at, zero_done);
        ARM_IS(&f, at + 1, CLIENT_TIMER_RETRY, END_DEADLINE + i + RETRY_PERIOD);
        at = f.mock.count;
        RX(&f, ack(PROTOCOL_TEST_DONE));
        CALLS(&f, at, CANCEL);
        check_retry_cancel(&f, at);
        STATE(&f, CLIENT_PROTOCOL_READY);
    }
}

static void invalid_final_counters(void)
{
    for (size_t started = 0; started <= 1; ++started) {
        scenario = started ? "submitted exceeds generated" : "never started, nonzero generated";
        fixture_t f;
        ready(&f);
        arm_test(&f, config, START_DEADLINE, END_DEADLINE);
        if (started) {
            start_generator(&f, START_DEADLINE);
        }
        end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
        size_t at = f.mock.count;
        DONE(&f, 1, started ? 2 : 0, CLIENT_FATAL);
        NO_CALLS(&f, at);
    }
}

static void source_validation(void)
{
    fixture_t f;
    boot(&f, true);
    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    size_t at = f.mock.count;
    for (size_t i = 0; i < ARRAY_SIZE(wrong_sources); ++i) {
        scenario = i == 0 ? "ACK: wrong IP" : "ACK: wrong port";
        RX_FROM(&f, wrong_sources[i], ack(PROTOCOL_REG_REQ));
        NO_CALLS(&f, at);
        STATE(&f, CLIENT_PROTOCOL_REGISTERING);
    }
    RX(&f, ack(PROTOCOL_REG_REQ));
    CALLS(&f, at, CANCEL, PTP);
    finish_sync(&f);
    at = f.mock.count;
    for (size_t i = 0; i < ARRAY_SIZE(wrong_sources); ++i) {
        scenario = i == 0 ? "new START_TEST: wrong IP" : "new START_TEST: wrong port";
        RX_FROM(&f, wrong_sources[i], start_message(config));
        NO_CALLS(&f, at);
        STATE(&f, CLIENT_PROTOCOL_READY);
    }
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    at = f.mock.count;
    for (size_t i = 0; i < ARRAY_SIZE(wrong_sources); ++i) {
        scenario = i == 0 ? "duplicate START_TEST: wrong IP" : "duplicate START_TEST: wrong port";
        RX_FROM(&f, wrong_sources[i], start_message(config));
        NO_CALLS(&f, at);
        scenario = i == 0 ? "REINIT: wrong IP" : "REINIT: wrong port";
        RX_FROM(&f, wrong_sources[i], reinit);
        NO_CALLS(&f, at);
        STATE(&f, CLIENT_PROTOCOL_ARMED);
    }
    scenario = "valid source";
    duplicate_start(&f);
    at = f.mock.count;
    RX(&f, reinit);
    CALLS(&f, at, RESET, NETWORK);
    STATE(&f, CLIENT_PROTOCOL_IDLE);
}

static void reinit_clears_lifecycle(void)
{
    const char *const states[] = {
        "registration pending", "running", "waiting for generator", "report pending",
    };
    for (size_t i = 0; i < ARRAY_SIZE(states); ++i) {
        scenario = states[i];
        fixture_t f;
        if (i == 0) {
            boot(&f, true);
            EVENT(&f, CLIENT_EVENT_NETWORK_READY);
        } else {
            ready(&f);
            arm_test(&f, config, START_DEADLINE, END_DEADLINE);
            start_generator(&f, START_DEADLINE);
            if (i >= 2) {
                end_test(&f, CLIENT_EVENT_TEST_TIMEOUT, END_DEADLINE);
            }
            if (i == 3) {
                DONE(&f, 513, 511, CLIENT_OK);
            }
        }
        size_t at = f.mock.count;
        RX(&f, reinit);
        /* The reset callback, not the FSM, cancels old timers and drops old events. */
        CALLS(&f, at, RESET, NETWORK);
        STATE(&f, CLIENT_PROTOCOL_IDLE);
        if (i == 0) {
            at = f.mock.count;
            RX(&f, reinit);
            CALLS(&f, at, RESET, NETWORK);
            STATE(&f, CLIENT_PROTOCOL_IDLE);
        }

        register_client(&f);
        finish_sync(&f);
        protocol_start_test_t new_config = config;
        new_config.packet_size_bytes = 512;
        new_config.start_time_ns = f.mock.sync_ns + INT64_C(6000000000);
        uint64_t start = f.mock.mono_ns + 6 * SECOND;
        arm_test(&f, new_config, start, start + 3 * SECOND);
    }
}

static void local_failures(void)
{
    fixture_t f;
    scenario = "network initialization";
    boot(&f, false);

    scenario = "PTP request";
    boot(&f, true);
    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    f.mock.ptp_ok = false;
    size_t at = f.mock.count;
    RX_FATAL(&f, ack(PROTOCOL_REG_REQ));
    CALLS(&f, at, CANCEL, PTP);
    check_retry_cancel(&f, at);

    scenario = "initial retry timer arm";
    boot(&f, true);
    at = f.mock.count;
    f.mock.fail_arm_in = 1;
    EVENT_RESULT(&f, CLIENT_EVENT_NETWORK_READY, CLIENT_FATAL);
    CALLS(&f, at, TX, ARM);
    TX_IS(&f, at, reg_req);
    ARM_IS(&f, at + 1, CLIENT_TIMER_RETRY, MONO_BASE + RETRY_PERIOD);

    scenario = "early retry notification rearm";
    boot(&f, true);
    EVENT(&f, CLIENT_EVENT_NETWORK_READY);
    at = f.mock.count;
    f.mock.fail_arm_in = 1;
    EVENT_RESULT(&f, CLIENT_EVENT_RETRY_TIMEOUT, CLIENT_FATAL);
    CALLS(&f, at, ARM);
    ARM_IS(&f, at, CLIENT_TIMER_RETRY, MONO_BASE + RETRY_PERIOD);

    scenario = "generator preparation";
    ready(&f);
    at = f.mock.count;
    f.mock.configure_result = CLIENT_CONFIG_FAILED;
    RX_FATAL(&f, start_message(config));
    CALLS(&f, at, CONFIGURE);

    for (unsigned arm = 1; arm <= 2; ++arm) {
        scenario = arm == 1 ? "first test timer arm" : "second test timer arm";
        ready(&f);
        at = f.mock.count;
        f.mock.fail_arm_in = arm;
        RX_FATAL(&f, start_message(config));
        if (arm == 1) {
            CALLS(&f, at, CONFIGURE, ARM);
        } else {
            CALLS(&f, at, CONFIGURE, ARM, ARM);
            CHECK(f.mock.calls[at + 1].data.timer.kind != f.mock.calls[at + 2].data.timer.kind);
        }
    }

    scenario = "start passes during preparation";
    ready(&f);
    at = f.mock.count;
    f.mock.configure_elapsed_ns = 5 * SECOND;
    RX_FATAL(&f, start_message(config));
    CALL(&f, at, CONFIGURE);
    /* The implementation may recheck before arming timers or just before committing. */
    CHECK(f.mock.count <= at + 3);
    for (size_t i = at + 1; i < f.mock.count; ++i) {
        CALL(&f, i, ARM);
    }

    scenario = "start passes during timer arms";
    ready(&f);
    at = f.mock.count;
    f.mock.arm_elapsed_ns = 5 * SECOND / 2;
    RX_FATAL(&f, start_message(config));
    CALLS(&f, at, CONFIGURE, ARM, ARM);

    scenario = "generator start";
    ready(&f);
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    at = f.mock.count;
    f.mock.start_ok = false;
    at_time(&f, START_DEADLINE, CLIENT_EVENT_START_TIME_REACHED, CLIENT_FATAL, __LINE__);
    CALLS(&f, at, START);

    scenario = "generator finalization";
    ready(&f);
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    start_generator(&f, START_DEADLINE);
    at = f.mock.count;
    f.mock.stop_ok = false;
    at_time(&f, END_DEADLINE, CLIENT_EVENT_TEST_TIMEOUT, CLIENT_FATAL, __LINE__);
    check_finalization(&f, at);

    scenario = "serialized reset";
    ready(&f);
    arm_test(&f, config, START_DEADLINE, END_DEADLINE);
    at = f.mock.count;
    f.mock.reset_ok = false;
    RX_FATAL(&f, reinit);
    CALLS(&f, at, RESET);

    scenario = "network initialization after successful reset";
    ready(&f);
    at = f.mock.count;
    f.mock.network_ok = false;
    RX_FATAL(&f, reinit);
    CALLS(&f, at, RESET, NETWORK);
}

int main(void)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } tests[] = {
        { "normal lifecycle", normal_lifecycle },
        { "PTP resync dispatch", ptp_resync_dispatch },
        { "reliable exchanges", reliable_exchanges },
        { "invalid and out-of-state events", rejects_invalid_and_out_of_state },
        { "deadline arithmetic", rejects_deadline_overflow },
        { "elapsed window", elapsed_window_both_orders },
        { "invalid final counters", invalid_final_counters },
        { "source validation", source_validation },
        { "REINIT lifecycle", reinit_clears_lifecycle },
        { "local failures", local_failures },
    };
    for (size_t i = 0; i < ARRAY_SIZE(tests); ++i) {
        test_name = tests[i].name;
        scenario = NULL;
        tests[i].run();
    }
    printf("test_client: %zu test groups passed\n", ARRAY_SIZE(tests));
    return EXIT_SUCCESS;
}
