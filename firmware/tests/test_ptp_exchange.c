/* From firmware/:
 * cc -std=c11 -Wall -Wextra -Werror -pedantic -Imain \
 *     main/ptp_codec.c main/ptp_exchange.c tests/test_ptp_exchange.c \
 *     -o /tmp/test_ptp_exchange && /tmp/test_ptp_exchange
 */
#include "ptp_exchange.h"

#include <assert.h>

#define MASTER_IP UINT32_C(0xc0000201)
#define OTHER_IP UINT32_C(0xc0000202)
#define EPOCH_NS INT64_C(1700000000000000000)

static const ptp_port_identity_t master = {.clock_id = {1}, .port_number = 1};
static const ptp_port_identity_t other_port = {.clock_id = {1}, .port_number = 2};
static const ptp_port_identity_t local = {.clock_id = {2}, .port_number = 1};

static ptp_message_t message(ptp_message_type_t type, uint16_t sequence_id,
                             int64_t timestamp_ns, int64_t correction)
{
    return (ptp_message_t){
        .type = type,
        .sequence_id = sequence_id,
        .source = master,
        .timestamp_ns = timestamp_ns,
        .correction_scaled_ns = correction,
        .requesting_port = local,
    };
}

static void observe_pair(ptp_exchange_t *state, int64_t t1_ns, int64_t t2_us,
                         int64_t sync_correction, int64_t follow_up_correction)
{
    const ptp_message_t sync = message(PTP_SYNC, 7, 0, sync_correction);
    const ptp_message_t follow_up = message(PTP_FOLLOW_UP, 7, t1_ns, follow_up_correction);
    ptp_observe_sync(state, &sync, MASTER_IP, t2_us);
    ptp_observe_sync(state, &follow_up, MASTER_IP, t2_us);
}

static void test_pairing_and_response(void)
{
    ptp_exchange_t state = {0};
    const int64_t t2_us = 1000000;
    const int64_t t3_us = t2_us + 100;
    const ptp_message_t sync = message(PTP_SYNC, 7, 0, 0);
    ptp_message_t follow_up = message(PTP_FOLLOW_UP, 7, EPOCH_NS + t2_us * 1000 - 100, 0);
    ptp_observe_sync(&state, &follow_up, MASTER_IP, t2_us - 1);
    assert(!ptp_exchange_begin(&state, t2_us, 42));
    ptp_observe_sync(&state, &sync, MASTER_IP, t2_us);
    assert(!ptp_exchange_begin(&state, t2_us, 42));

    follow_up.sequence_id = 8;
    ptp_observe_sync(&state, &follow_up, MASTER_IP, t2_us + 1);
    follow_up.sequence_id = 7;
    ptp_observe_sync(&state, &follow_up, OTHER_IP, t2_us + 1);
    follow_up.source = other_port;
    ptp_observe_sync(&state, &follow_up, MASTER_IP, t2_us + 1);
    assert(!ptp_exchange_begin(&state, t2_us + 1, 42));
    follow_up.source = master;
    ptp_observe_sync(&state, &follow_up, MASTER_IP, t2_us + 1);

    ptp_message_t next_sync = message(PTP_SYNC, 8, 0, 0);
    next_sync.source = other_port;
    ptp_observe_sync(&state, &next_sync, OTHER_IP, t2_us + 2);
    assert(ptp_exchange_begin(&state, t2_us + 2, 42));
    assert(state.pending_exchange.active && state.pending_exchange.sequence_id == 42);

    ptp_sample_t sample = {.offset_ns = -1, .delay_ns = -1, .sequence_id = 9};
    ptp_message_t response = message(PTP_DELAY_RESP, 42, EPOCH_NS + t3_us * 1000 + 300, 0);
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, t3_us, &sample));
    ptp_exchange_sent(&state, t3_us);
    ptp_exchange_sent(&state, t3_us + 1);

    follow_up.sequence_id = 8;
    follow_up.source = other_port;
    ptp_observe_sync(&state, &follow_up, OTHER_IP, t3_us + 1);
    assert(!ptp_exchange_begin(&state, t3_us + 1, 43));
    const int64_t now = t3_us + 2;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, t3_us - 1, &sample));
    response.type = PTP_FOLLOW_UP;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    response.type = PTP_DELAY_RESP;
    assert(!ptp_exchange_response(&state, &response, OTHER_IP, &local, now, &sample));
    response.source = other_port;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    assert(!ptp_exchange_response(&state, &response, OTHER_IP, &local, now, &sample));
    response.source = master;
    response.sequence_id = 7;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    response.sequence_id = 42;
    response.requesting_port = master;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    assert(state.pending_exchange.active && state.pending_exchange.sequence_id == 42);
    assert(sample.offset_ns == -1 && sample.delay_ns == -1 && sample.sequence_id == 9);

    response.requesting_port = local;
    assert(ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    assert(sample.offset_ns == EPOCH_NS + 100 && sample.delay_ns == 200 && sample.sequence_id == 42);
    assert(!state.pending_exchange.active);
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, now, &sample));
    assert(ptp_exchange_begin(&state, now, 43));
    ptp_exchange_cancel(&state);
    assert(!state.pending_exchange.active);
    assert(!ptp_exchange_begin(&state, now, 44));
}

static void test_freshness_and_timeout(void)
{
    ptp_exchange_t state = {0};
    const ptp_message_t sync = message(PTP_SYNC, 7, 0, 0);
    const ptp_message_t follow_up = message(PTP_FOLLOW_UP, 7, 0, 0);
    const int64_t freshness = 3000000;
    const int64_t timeout = 2000000;
    ptp_observe_sync(&state, &sync, MASTER_IP, 0);
    ptp_observe_sync(&state, &follow_up, MASTER_IP, freshness);
    assert(!ptp_exchange_begin(&state, freshness, 42));
    assert(!state.latest_sync.valid);

    ptp_observe_sync(&state, &sync, MASTER_IP, freshness);
    ptp_observe_sync(&state, &follow_up, MASTER_IP, freshness + 1);
    assert(!ptp_exchange_begin(&state, 2 * freshness, 42));

    const int64_t begun = 3 * freshness - 1;
    observe_pair(&state, 0, 2 * freshness, 0, 0);
    assert(ptp_exchange_begin(&state, begun, 42));
    ptp_exchange_sent(&state, begun);
    assert(!ptp_exchange_expire(&state, begun + timeout - 1));
    const ptp_message_t response = message(PTP_DELAY_RESP, 42, begun * 1000, 0);
    ptp_sample_t sample;
    assert(!ptp_exchange_response(&state, &response, MASTER_IP, &local, begun + timeout, &sample));
    assert(ptp_exchange_expire(&state, begun + timeout));
    assert(!state.pending_exchange.active);
    assert(!ptp_exchange_expire(&state, begun + timeout));
    assert(!ptp_exchange_begin(&state, begun + timeout, 43));

    const int64_t unsent = begun + timeout + 1;
    observe_pair(&state, 0, unsent, 0, 0);
    assert(ptp_exchange_begin(&state, unsent, 43));
    assert(ptp_exchange_expire(&state, unsent + timeout));

    observe_pair(&state, 0, INT64_MIN, 0, 0);
    assert(!ptp_exchange_begin(&state, INT64_MAX, 42));
    observe_pair(&state, 0, INT64_MAX - 1, 0, 0);
    assert(ptp_exchange_begin(&state, INT64_MAX - 1, 42));
    assert(!ptp_exchange_expire(&state, INT64_MAX));
}

static void check_sample(int64_t t1_ns, int64_t t2_us, int64_t t3_us, int64_t t4_ns,
                         int64_t sync_correction, int64_t follow_up_correction,
                         int64_t response_correction, bool valid, int64_t offset, int64_t delay)
{
    ptp_exchange_t state = {0};
    observe_pair(&state, t1_ns, t2_us, sync_correction, follow_up_correction);
    assert(ptp_exchange_begin(&state, t2_us, 42));
    ptp_exchange_sent(&state, t3_us);
    const ptp_message_t response = message(PTP_DELAY_RESP, 42, t4_ns, response_correction);
    ptp_sample_t sample = {.offset_ns = -1, .delay_ns = -1, .sequence_id = 9};
    assert(ptp_exchange_response(&state, &response, MASTER_IP, &local, t3_us, &sample) == valid);
    assert(!state.pending_exchange.active);
    if (valid) {
        assert(sample.offset_ns == offset && sample.delay_ns == delay && sample.sequence_id == 42);
    } else {
        assert(sample.offset_ns == -1 && sample.delay_ns == -1 && sample.sequence_id == 9);
    }
}

static void test_correction(void)
{
    /* Corrected legs 11.75 / 20.25 ns, then reversed. Offset truncates toward zero. */
    check_sample(989, 1, 2, 2021, -81920, 32768, 49152, true, 4, 16);
    check_sample(979, 1, 2, 2011, 81920, -32768, -49152, true, -4, 16);
    /* Full-width corrections need not fit in one scaled int64_t before division. */
    const int64_t half = INT64_C(1) << 47;
    check_sample(0, 0, 0, 0, INT64_MIN, INT64_MIN, 0, true, -half, half);
    check_sample(0, 0, 0, 0, 0, 0, 0, true, 0, 0);
}

static void test_reject_invalid_arithmetic(void)
{
    const int64_t max_us = INT64_MAX / 1000;
    check_sample(1001, 1, 2, 2000, 0, 0, 0, false, 0, 0);
    check_sample(1000, 1, 2, 2000, 1, 0, 0, false, 0, 0);
    check_sample(0, max_us + 1, max_us + 1, 0, 0, 0, 0, false, 0, 0);
    check_sample(0, max_us, max_us + 1, 0, 0, 0, 0, false, 0, 0);
    check_sample(INT64_MIN, 1, 2, 0, 0, 0, 0, false, 0, 0);
    check_sample(0, 1, 2, INT64_MIN, 0, 0, 0, false, 0, 0);
    check_sample(0, max_us, max_us, 0, INT64_MIN, 0, 0, false, 0, 0);
}

int main(void)
{
    test_pairing_and_response();
    test_freshness_and_timeout();
    test_correction();
    test_reject_invalid_arithmetic();
    return 0;
}
