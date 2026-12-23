/* From firmware/:
 * cc -std=c11 -Wall -Wextra -Werror -pedantic -Imain -I../protocol \
 *     main/test_data_run.c ../protocol/protocol.c tests/test_test_data_run.c \
 *     -o /tmp/test_test_data_run && /tmp/test_test_data_run
 */
#include "test_data_run.h"

#include <assert.h>
#include <string.h>

#define SECOND UINT64_C(1000000000)

static const protocol_start_test_t config = {
    .start_delay_ms = 2000, /* The run gets its monotonic window from end_ns. */
    .duration_s = 1,
    .packet_rate_hz = 3,
    .packet_size_bytes = TEST_DATA_MAX_PAYLOAD
};

typedef struct {
    uint64_t now, stamp_elapsed, submit_elapsed, last_submit_ns;
    uint64_t stamp_value;
    bool have_stamp, submit_ok;
    unsigned stamps, attempts;
    size_t size;
    protocol_test_data_t data;
} fake_io_t;

static uint64_t monotonic_ns(void *context)
{
    const fake_io_t *fake = context;
    return fake->now;
}

static bool timestamp_placeholder(void *context, uint64_t *stamp)
{
    fake_io_t *fake = context;
    ++fake->stamps;
    fake->now += fake->stamp_elapsed;
    if (!fake->have_stamp) {
        return false;
    }
    *stamp = fake->stamp_value;
    return true;
}

static bool submit(void *context, const uint8_t *buffer, size_t size)
{
    fake_io_t *fake = context;
    ++fake->attempts;
    fake->last_submit_ns = fake->now;
    fake->size = size;
    protocol_message_t message;
    assert(protocol_decode(buffer, size, &message));
    assert(message.type == PROTOCOL_TEST_DATA);
    fake->data = message.body.test_data;
    fake->now += fake->submit_elapsed;
    return fake->submit_ok;
}

static test_data_io_t make_io(fake_io_t *fake)
{
    return (test_data_io_t){fake, monotonic_ns, timestamp_placeholder, submit};
}

static void test_payload_window_and_restart(void)
{
    test_data_run_t run;
    fake_io_t fake = {.now = SECOND - 1, .have_stamp = true, .submit_ok = true,
                      .stamp_value = UINT64_C(2)};
    const test_data_io_t io = make_io(&fake);
    uint8_t buffer[TEST_DATA_MAX_PAYLOAD + 1];
    memset(buffer, 0xa5, sizeof(buffer));

    assert(test_data_run_start(&run, &config, 0xe7, 2 * SECOND));
    assert(run.start_ns == SECOND && run.next_ns == SECOND && run.end_ns == 2 * SECOND);
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_WAITING);
    assert(run.next_ns == SECOND && fake.stamps == 0 && fake.attempts == 0);

    fake.now = SECOND;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(fake.attempts == 1 && fake.stamps == 1 && fake.last_submit_ns == SECOND);
    assert(fake.size == TEST_DATA_MAX_PAYLOAD);
    assert(fake.data.length == TEST_DATA_MAX_PAYLOAD - PROTOCOL_TEST_DATA_HEADER_SIZE);
    assert(fake.data.seq_id == 0 && fake.data.tx_tsf_us == UINT64_C(2) && fake.data.sta_tag == 0xe7);
    for (size_t i = PROTOCOL_TEST_DATA_HEADER_SIZE; i < fake.size; ++i) {
        assert(buffer[i] == 0);
    }
    assert(buffer[fake.size] == 0xa5);
    assert(run.counters.generated == 1 && run.counters.submitted == 1);
    assert(run.next_ns == SECOND + UINT64_C(333333334));

    fake.now = run.next_ns - 1;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_WAITING);
    assert(fake.stamps == 1 && fake.attempts == 1);
    ++fake.now;
    fake.stamp_value = UINT64_MAX;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(fake.data.seq_id == 1 && fake.data.tx_tsf_us == UINT64_MAX);
    assert(run.next_ns == SECOND + UINT64_C(666666667));

    fake.now = 2 * SECOND;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(run.next_ns == run.end_ns && fake.stamps == 2 && fake.attempts == 2);
    ++fake.now;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(fake.stamps == 2 && fake.attempts == 2);

    protocol_start_test_t header_only = config;
    header_only.packet_size_bytes = PROTOCOL_TEST_DATA_HEADER_SIZE;
    assert(test_data_run_start(&run, &header_only, 3, 4 * SECOND));
    assert(run.next_ns == 3 * SECOND && run.counters.generated == 0 && run.counters.submitted == 0);
    fake.now = 3 * SECOND;
    fake.stamp_value = UINT64_C(1) << 63;
    assert(test_data_run_step(&run, &io, buffer, header_only.packet_size_bytes) == TEST_DATA_PROGRESS);
    assert(fake.data.seq_id == 0 && fake.data.tx_tsf_us == (UINT64_C(1) << 63) && fake.data.sta_tag == 3);
    assert(fake.size == PROTOCOL_TEST_DATA_HEADER_SIZE && fake.data.length == 0);
}

static void test_skip_slots_and_failed_submit(void)
{
    protocol_start_test_t fast = config;
    fast.packet_rate_hz = TEST_DATA_MAX_RATE_HZ;
    test_data_run_t run;
    fake_io_t fake = {.now = 3250000, .submit_elapsed = 750000, .have_stamp = true,
                      .stamp_value = UINT64_C(1)};
    const test_data_io_t io = make_io(&fake);
    uint8_t buffer[TEST_DATA_MAX_PAYLOAD];
    assert(test_data_run_start(&run, &fast, 0, SECOND));

    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(fake.attempts == 1 && fake.last_submit_ns == 3250000 && fake.data.seq_id == 0);
    assert(run.counters.generated == 1 && run.counters.submitted == 0);
    assert(fake.now == 4000000 && run.next_ns == 4500000);
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_WAITING);
    assert(fake.attempts == 1 && fake.stamps == 1);

    fake.now = run.next_ns;
    fake.submit_elapsed = 0;
    fake.submit_ok = true;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(fake.attempts == 2 && fake.data.seq_id == 1);
    assert(run.counters.generated == 2 && run.counters.submitted == 1);
    assert(run.next_ns == 5000000);

    fake.now = SECOND - 500000;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(run.next_ns == SECOND && fake.attempts == 3 && fake.data.seq_id == 2);
    fake.now = SECOND - 1;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_WAITING);
    assert(fake.attempts == 3 && fake.stamps == 3);
}

static void test_missing_timestamp(void)
{
    test_data_run_t run;
    fake_io_t fake = {.stamp_elapsed = 400000000, .submit_ok = true,
                      .stamp_value = UINT64_C(7)};
    const test_data_io_t io = make_io(&fake);
    uint8_t buffer[TEST_DATA_MAX_PAYLOAD];
    assert(test_data_run_start(&run, &config, 0, SECOND));

    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(run.next_ns == 666666667 && fake.stamps == 1 && fake.attempts == 0);
    assert(run.counters.generated == 0 && run.counters.submitted == 0);
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_WAITING);
    assert(fake.stamps == 1);

    fake.now = run.next_ns;
    fake.stamp_elapsed = 0;
    fake.have_stamp = true;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(run.next_ns == SECOND && fake.attempts == 1 && fake.data.seq_id == 0);
    assert(run.counters.generated == 1 && run.counters.submitted == 1);
}

static void test_deadline_crossings(void)
{
    test_data_run_t run;
    fake_io_t fake = {.now = SECOND - 1, .stamp_elapsed = 1, .have_stamp = true,
                      .submit_ok = true, .stamp_value = UINT64_C(3)};
    const test_data_io_t io = make_io(&fake);
    uint8_t buffer[TEST_DATA_MAX_PAYLOAD];
    assert(test_data_run_start(&run, &config, 0, SECOND));
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(run.next_ns == SECOND && fake.stamps == 1 && fake.attempts == 0);
    assert(run.counters.generated == 0 && run.counters.submitted == 0);

    fake.now = 2 * SECOND - 1;
    fake.have_stamp = false;
    assert(test_data_run_start(&run, &config, 0, 2 * SECOND));
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(run.next_ns == 2 * SECOND && fake.stamps == 2 && fake.attempts == 0);
    assert(run.counters.generated == 0 && run.counters.submitted == 0);

    fake.now = 3 * SECOND - 1;
    fake.have_stamp = true;
    fake.stamp_elapsed = 0;
    fake.submit_elapsed = 2;
    assert(test_data_run_start(&run, &config, 0, 3 * SECOND));
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(run.next_ns == 3 * SECOND && fake.attempts == 1 && fake.last_submit_ns == 3 * SECOND - 1);
    assert(run.counters.generated == 1 && run.counters.submitted == 1);
}

static void test_validation_and_large_deadline(void)
{
    test_data_run_t run;
    assert(!test_data_config_supported(NULL));
    assert(!test_data_run_start(NULL, &config, 0, SECOND));
    assert(!test_data_run_start(&run, &config, 0, SECOND - 1));
    protocol_start_test_t limits = config;
    limits.duration_s = 0;
    assert(!test_data_config_supported(&limits));
    limits.duration_s = UINT16_MAX;
    limits.packet_rate_hz = 0;
    assert(!test_data_config_supported(&limits));
    limits.packet_rate_hz = TEST_DATA_MAX_RATE_HZ + 1;
    assert(!test_data_config_supported(&limits));
    limits.packet_rate_hz = TEST_DATA_MAX_RATE_HZ;
    limits.packet_size_bytes = PROTOCOL_TEST_DATA_HEADER_SIZE - 1;
    assert(!test_data_config_supported(&limits));
    limits.packet_size_bytes = TEST_DATA_MAX_PAYLOAD + 1;
    assert(!test_data_config_supported(&limits));
    assert(!test_data_run_start(&run, &limits, 0, UINT64_MAX));

    limits.packet_size_bytes = TEST_DATA_MAX_PAYLOAD;
    assert(test_data_config_supported(&limits));
    assert(test_data_run_start(&run, &limits, 0, UINT64_MAX));
    assert(run.next_ns == UINT64_MAX - UINT16_MAX * SECOND);
    fake_io_t fake = {.now = UINT64_MAX - 1, .have_stamp = true, .submit_ok = true,
                      .stamp_value = UINT64_C(5)};
    const test_data_io_t io = make_io(&fake);
    uint8_t buffer[TEST_DATA_MAX_PAYLOAD];
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer) - 1) == TEST_DATA_ERROR);
    assert(fake.stamps == 0 && fake.attempts == 0 && run.counters.generated == 0);
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_PROGRESS);
    assert(run.next_ns == UINT64_MAX && fake.attempts == 1 && fake.data.seq_id == 0);
    fake.now = UINT64_MAX;
    assert(test_data_run_step(&run, &io, buffer, sizeof(buffer)) == TEST_DATA_ENDED);
    assert(fake.stamps == 1 && fake.attempts == 1);
}

int main(void)
{
    test_payload_window_and_restart();
    test_skip_slots_and_failed_submit();
    test_missing_timestamp();
    test_deadline_crossings();
    test_validation_and_large_deadline();
    return 0;
}
