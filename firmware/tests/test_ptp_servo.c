/* From firmware/:
 * cc -std=c11 -Wall -Wextra -Werror -pedantic -Imain \
 *     main/ptp_servo.c tests/test_ptp_servo.c -o /tmp/test_ptp_servo && /tmp/test_ptp_servo
 */
#include "ptp_servo.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define EPOCH_NS INT64_C(1790000000000000000)
#define DRIFT_PPB INT64_C(-30000)
#define DELAY_NS INT64_C(1000000)

static uint32_t random_state = 1;

static int64_t random_below(int64_t limit)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return (int64_t)(random_state % (uint32_t)limit);
}

static int64_t true_offset(int64_t local_us)
{
    return EPOCH_NS + local_us * DRIFT_PPB / 1000000;
}

/* Extra downlink and uplink queueing on otherwise symmetric paths. */
static ptp_sample_t make_sample(int64_t local_us, int64_t down_ns, int64_t up_ns)
{
    return (ptp_sample_t){
        .local_us = local_us,
        .offset_ns = true_offset(local_us) + (up_ns - down_ns) / 2,
        .delay_ns = DELAY_NS + (up_ns + down_ns) / 2,
    };
}

static int64_t queueing(void)
{
    const int64_t kind = random_below(100);
    return kind < 5 ? random_below(30000000) : kind < 30 ? random_below(3000000) : random_below(600000);
}

/* Noise modelled on the measured runs: the clock must stay close and never jump. */
static void test_noisy_tracking(int64_t interval_us)
{
    int64_t worst = 0, worst_raw = 0;
    for (unsigned run = 0; run < 200; ++run) {
        ptp_servo_t servo = {0};
        ptp_clock_model_t model;
        bool ready = false;
        int64_t previous_ns = 0;
        for (int64_t t = 1000000; t < 60000000; t += 5000) {
            if (t % interval_us == 0) {
                const ptp_sample_t sample = make_sample(t, queueing(), queueing());
                ptp_servo_add(&servo, &sample);
                if (servo.count >= 8 || ready) {
                    ptp_estimate_t estimate;
                    assert(ptp_servo_estimate(&servo, t, &estimate));
                    assert(ptp_model_update(ready ? &model : NULL, &estimate, t, &model));
                    ready = true;
                }
                if (llabs(sample.offset_ns - true_offset(t)) > worst_raw) {
                    worst_raw = llabs(sample.offset_ns - true_offset(t));
                }
            }
            if (!ready) {
                continue;
            }
            int64_t now_ns;
            assert(ptp_model_read(&model, t, &now_ns));
            if (previous_ns != 0) {
                /* 5 ms steps: always forward, and within 1% of the local clock. */
                assert(llabs(now_ns - previous_ns - 5000000) < 50000);
            }
            previous_ns = now_ns;
            const int64_t error = llabs(now_ns - t * 1000 - true_offset(t));
            if (t > 20000000 && error > worst) {
                worst = error;
            }
        }
    }
    printf("interval %4d ms: worst raw sample %5d us, worst clock error %4d us\n",
           (int)(interval_us / 1000), (int)(worst_raw / 1000), (int)(worst / 1000));
    assert(worst < 500000);
}

static void test_single_bad_sample(void)
{
    ptp_servo_t servo = {0};
    int64_t t = 0;
    for (unsigned i = 0; i < 40; ++i) {
        t += 125000;
        const ptp_sample_t sample = make_sample(t, 0, 0);
        ptp_servo_add(&servo, &sample);
    }
    const ptp_sample_t bad = make_sample(t + 125000, 32000000, 0);
    ptp_servo_add(&servo, &bad);
    ptp_estimate_t estimate;
    assert(ptp_servo_estimate(&servo, t + 125000, &estimate));
    assert(llabs(estimate.offset_ns - true_offset(t + 125000)) < 10000);
    assert(estimate.min_delay_ns == DELAY_NS);
}

static void test_master_step(void)
{
    ptp_servo_t servo = {0};
    const int64_t step = INT64_C(37000000000);
    int64_t t = 0;
    for (unsigned i = 0; i < 45; ++i) {
        t += 125000;
        ptp_sample_t sample = make_sample(t, 0, 0);
        sample.offset_ns += i >= 40 ? step : 0;
        ptp_servo_add(&servo, &sample);
    }
    assert(servo.count == 5);
    ptp_estimate_t estimate;
    assert(ptp_servo_estimate(&servo, t, &estimate));
    assert(llabs(estimate.offset_ns - true_offset(t) - step) < 50000);
}

static void test_model(void)
{
    ptp_estimate_t estimate = {.offset_ns = 1000000000, .rate_ppb = 20000};
    ptp_clock_model_t model;
    int64_t now;
    assert(ptp_model_update(NULL, &estimate, 1000000, &model));
    assert(!ptp_model_read(&model, 999999, &now));
    assert(ptp_model_read(&model, 1000000, &now) && now == 2000000000);
    assert(ptp_model_read(&model, 3500000, &now) && now == 4500050000);

    /* A 1 ms correction is continuous, spread over 1 s, then held. */
    estimate = (ptp_estimate_t){.offset_ns = 999000000};
    model.rate_ppb = 0;
    assert(ptp_model_update(&model, &estimate, 2000000, &model));
    assert(ptp_model_read(&model, 2000000, &now) && now == 3000000000);
    assert(ptp_model_read(&model, 2500000, &now) && now == 3499500000);
    assert(ptp_model_read(&model, 5000000, &now) && now == 5999000000);

    /* Larger errors are corrected at once. */
    estimate.offset_ns = 5000000000;
    assert(ptp_model_update(&model, &estimate, 6000000, &model));
    assert(ptp_model_read(&model, 6000000, &now) && now == 11000000000);

    estimate.offset_ns = INT64_MAX;
    assert(!ptp_model_update(NULL, &estimate, 1, &model));
    assert(!ptp_model_update(NULL, &estimate, -1, &model));
    const ptp_servo_t empty = {0};
    assert(!ptp_servo_estimate(&empty, 0, &estimate));
}

int main(void)
{
    test_noisy_tracking(125000);
    test_noisy_tracking(300000);
    test_noisy_tracking(1500000);
    test_single_bad_sample();
    test_master_step();
    test_model();
    return 0;
}
