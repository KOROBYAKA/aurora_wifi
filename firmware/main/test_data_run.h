#ifndef TEST_DATA_RUN_H
#define TEST_DATA_RUN_H

#include "protocol.h"

enum { TEST_DATA_MAX_PAYLOAD = 1472, TEST_DATA_MAX_RATE_HZ = 2000 };

typedef struct {
    uint64_t start_ns, end_ns, next_ns;
    uint16_t rate_hz, packet_size;
    uint8_t tag;
    protocol_test_done_t counters;
} test_data_run_t;

typedef struct {
    void *context;
    uint64_t (*monotonic_ns)(void *);
    /* Fills a nonzero placeholder for the TEST_DATA tx_tsf_us slot; the real
     * TSF is written by submit() just before the UDP send. Returning false
     * skips this slot entirely (no generated/submitted increment). */
    bool (*timestamp_placeholder)(void *, uint64_t *);
    bool (*submit)(void *, const uint8_t *, size_t);
} test_data_io_t;

typedef enum {
    TEST_DATA_WAITING,
    TEST_DATA_PROGRESS,
    TEST_DATA_ENDED,
    TEST_DATA_ERROR
} test_data_step_t;

bool test_data_config_supported(const protocol_start_test_t *config);
/* Resets the run for the original monotonic window ending at end_ns. */
bool test_data_run_start(test_data_run_t *run, const protocol_start_test_t *config,
                         uint8_t tag, uint64_t end_ns);
/* Use after a successful start. WAITING and PROGRESS leave next_ns as the next wakeup.
 * A missing timestamp skips the slot. submit consumes the datagram synchronously and
 * returns true only for successful submission. Counters remain available on all results.
 */
test_data_step_t test_data_run_step(test_data_run_t *run, const test_data_io_t *io,
                                   uint8_t *buffer, size_t capacity);

#endif
