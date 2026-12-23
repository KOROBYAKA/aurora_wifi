#include "test_data_run.h"

#define NS_PER_SECOND UINT64_C(1000000000)

bool test_data_config_supported(const protocol_start_test_t *config)
{
    return protocol_start_test_valid(config) && config->packet_rate_hz <= TEST_DATA_MAX_RATE_HZ &&
           config->packet_size_bytes <= TEST_DATA_MAX_PAYLOAD;
}

bool test_data_run_start(test_data_run_t *run, const protocol_start_test_t *config,
                         uint8_t tag, uint64_t end_ns)
{
    if (!run || !test_data_config_supported(config)) {
        return false;
    }
    const uint64_t duration = config->duration_s * NS_PER_SECOND;
    if (end_ns < duration) {
        return false;
    }
    const uint64_t start_ns = end_ns - duration;
    *run = (test_data_run_t){
        .start_ns = start_ns,
        .end_ns = end_ns,
        .next_ns = start_ns,
        .rate_hz = config->packet_rate_hz,
        .packet_size = config->packet_size_bytes,
        .tag = tag
    };
    return true;
}

static test_data_step_t end_run(test_data_run_t *run)
{
    run->next_ns = run->end_ns;
    return TEST_DATA_ENDED;
}

static test_data_step_t advance_slot(test_data_run_t *run, uint64_t now)
{
    if (now >= run->end_ns) {
        return end_run(run);
    }
    /* Slot n is at ceil(n * 1 s / rate) from the original start. Find the first
     * slot strictly after now. Both products are bounded by UINT16_MAX * 2000 * 1 s.
     */
    const uint64_t rate = run->rate_hz;
    const uint64_t slot = (now - run->start_ns) * rate / NS_PER_SECOND + 1;
    const uint64_t offset = (slot * NS_PER_SECOND + rate - 1) / rate;
    run->next_ns = offset < run->end_ns - run->start_ns ? run->start_ns + offset : run->end_ns;
    return TEST_DATA_PROGRESS;
}

test_data_step_t test_data_run_step(test_data_run_t *run, const test_data_io_t *io,
                                   uint8_t *buffer, size_t capacity)
{
    if (!run || !io || !io->monotonic_ns || !io->timestamp_placeholder || !io->submit) {
        return TEST_DATA_ERROR;
    }
    const uint64_t now = io->monotonic_ns(io->context);
    if (now >= run->end_ns) {
        return end_run(run);
    }
    if (now < run->next_ns) {
        return TEST_DATA_WAITING;
    }
    if (!buffer || capacity < run->packet_size || run->counters.generated > UINT32_MAX) {
        return TEST_DATA_ERROR;
    }

    protocol_message_t message = {
        .type = PROTOCOL_TEST_DATA,
        .body.test_data = {
            .length = (uint16_t)(run->packet_size - PROTOCOL_TEST_DATA_HEADER_SIZE),
            .seq_id = (uint32_t)run->counters.generated,
            .sta_tag = run->tag
        }
    };
    if (io->timestamp_placeholder(io->context, &message.body.test_data.tx_tsf_us)) {
        const size_t size = protocol_encode(&message, buffer, capacity);
        if (io->monotonic_ns(io->context) >= run->end_ns) {
            return end_run(run);
        }
        if (size != run->packet_size) {
            return TEST_DATA_ERROR;
        }
        ++run->counters.generated;
        if (io->submit(io->context, buffer, size)) {
            ++run->counters.submitted;
        }
    }
    return advance_slot(run, io->monotonic_ns(io->context));
}
