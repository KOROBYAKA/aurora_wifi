#include "ptp_exchange.h"

#define SYNC_FRESH_US UINT64_C(3000000)
#define RESPONSE_TIMEOUT_US UINT64_C(2000000)
#define NS_PER_US INT64_C(1000)
#define SCALED_PER_NS INT64_C(65536)
#define HALF_SCALED_DIVISOR (2 * SCALED_PER_NS)

static bool recent(int64_t now_us, int64_t then_us, uint64_t limit_us)
{
    return now_us >= then_us && (uint64_t)now_us - (uint64_t)then_us < limit_us;
}

static bool same_master(const ptp_sync_pair_t *sync, const ptp_message_t *message,
                        uint32_t source_ip)
{
    return sync->source_ip == source_ip && ptp_port_equal(&sync->source, &message->source);
}

void ptp_observe_sync(ptp_exchange_t *state, const ptp_message_t *message,
                      uint32_t source_ip, int64_t received_us)
{
    ptp_sync_pair_t *waiting = &state->awaiting_follow_up;

    if (message->type == PTP_SYNC) {
        *waiting = (ptp_sync_pair_t){
            .valid = true,
            .sequence_id = message->sequence_id,
            .source = message->source,
            .source_ip = source_ip,
            .received_us = received_us,
            .sync_correction = message->correction_scaled_ns,
        };
    } else if (message->type == PTP_FOLLOW_UP && waiting->valid &&
               waiting->sequence_id == message->sequence_id &&
               same_master(waiting, message, source_ip) &&
               recent(received_us, waiting->received_us, SYNC_FRESH_US)) {
        waiting->t1_ns = message->timestamp_ns;
        waiting->follow_up_correction = message->correction_scaled_ns;
        state->latest_sync = *waiting;
        waiting->valid = false;
    }
}

bool ptp_exchange_begin(ptp_exchange_t *state, int64_t now_us, uint16_t request_sequence)
{
    ptp_sync_pair_t *sync = &state->latest_sync;
    if (state->pending_exchange.active || !sync->valid ||
        !recent(now_us, sync->received_us, SYNC_FRESH_US)) {
        return false;
    }

    state->pending_exchange = (ptp_pending_exchange_t){
        .active = true,
        .sequence_id = request_sequence,
        .begun_us = now_us,
        .sync = *sync,
    };
    sync->valid = false;
    return true;
}

void ptp_exchange_sent(ptp_exchange_t *state, int64_t sent_us)
{
    ptp_pending_exchange_t *pending = &state->pending_exchange;
    if (pending->active && !pending->sent &&
        recent(sent_us, pending->begun_us, RESPONSE_TIMEOUT_US)) {
        pending->sent_us = sent_us;
        pending->sent = true;
    }
}

void ptp_exchange_cancel(ptp_exchange_t *state)
{
    state->pending_exchange = (ptp_pending_exchange_t){0};
}

bool ptp_exchange_expire(ptp_exchange_t *state, int64_t now_us)
{
    const ptp_pending_exchange_t *pending = &state->pending_exchange;
    if (!pending->active || now_us < pending->begun_us ||
        recent(now_us, pending->begun_us, RESPONSE_TIMEOUT_US)) {
        return false;
    }

    ptp_exchange_cancel(state);
    return true;
}

static bool us_to_ns(int64_t us, int64_t *ns)
{
    if (us < INT64_MIN / NS_PER_US || us > INT64_MAX / NS_PER_US) {
        return false;
    }
    *ns = us * NS_PER_US;
    return true;
}

static bool difference(int64_t a, int64_t b, int64_t *result)
{
    if ((b > 0 && a < INT64_MIN + b) || (b < 0 && a > INT64_MAX + b)) {
        return false;
    }
    *result = a - b;
    return true;
}

static bool finish_half(int64_t whole, int64_t correction, int64_t remainder,
                        bool nonnegative, int64_t *result)
{
    correction += remainder / HALF_SCALED_DIVISOR;
    remainder %= HALF_SCALED_DIVISOR;
    if ((correction > 0 && whole > INT64_MAX - correction) ||
        (correction < 0 && whole < INT64_MIN - correction)) {
        return false;
    }
    whole += correction;

    if ((nonnegative && (whole < 0 || (whole == 0 && remainder < 0))) ||
        (whole == INT64_MAX && remainder > 0) ||
        (whole == INT64_MIN && remainder < 0)) {
        return false;
    }

    /* Truncate the final value toward zero, even when the fraction has the opposite sign. */
    if (whole > 0 && remainder < 0) {
        --whole;
    } else if (whole < 0 && remainder > 0) {
        ++whole;
    }
    *result = whole;
    return true;
}

static bool calculate_sample(const ptp_pending_exchange_t *pending,
                             const ptp_message_t *response, ptp_sample_t *sample)
{
    const ptp_sync_pair_t *sync = &pending->sync;
    int64_t t2_ns, t3_ns, forward, reverse;
    if (!us_to_ns(sync->received_us, &t2_ns) || !us_to_ns(pending->sent_us, &t3_ns) ||
        !difference(t2_ns, sync->t1_ns, &forward) ||
        !difference(response->timestamp_ns, t3_ns, &reverse)) {
        return false;
    }

    /* Divide before adding to avoid overflow. Carry all remainders in 2^-17 ns
       units, so odd nanoseconds and fractional corrections survive the halving. */
    const int64_t forward_correction = sync->sync_correction / HALF_SCALED_DIVISOR +
                                       sync->follow_up_correction / HALF_SCALED_DIVISOR;
    const int64_t forward_remainder = sync->sync_correction % HALF_SCALED_DIVISOR +
                                      sync->follow_up_correction % HALF_SCALED_DIVISOR;
    const int64_t reverse_correction = response->correction_scaled_ns / HALF_SCALED_DIVISOR;
    const int64_t reverse_remainder = response->correction_scaled_ns % HALF_SCALED_DIVISOR;
    const int64_t forward_fraction = (forward % 2) * SCALED_PER_NS - forward_remainder;
    const int64_t reverse_fraction = (reverse % 2) * SCALED_PER_NS - reverse_remainder;

    return finish_half(forward / 2 + reverse / 2, -forward_correction - reverse_correction,
                       forward_fraction + reverse_fraction, true, &sample->delay_ns) &&
           finish_half(reverse / 2 - forward / 2, forward_correction - reverse_correction,
                       reverse_fraction - forward_fraction, false, &sample->offset_ns);
}

bool ptp_exchange_response(ptp_exchange_t *state, const ptp_message_t *message,
                           uint32_t source_ip, const ptp_port_identity_t *local,
                           int64_t now_us, ptp_sample_t *sample)
{
    const ptp_pending_exchange_t *pending = &state->pending_exchange;
    if (!pending->active || !pending->sent || message->type != PTP_DELAY_RESP ||
        message->sequence_id != pending->sequence_id ||
        !same_master(&pending->sync, message, source_ip) ||
        !ptp_port_equal(&message->requesting_port, local) || now_us < pending->sent_us ||
        !recent(now_us, pending->begun_us, RESPONSE_TIMEOUT_US)) {
        return false;
    }

    ptp_sample_t result = {.sequence_id = pending->sequence_id};
    bool valid = calculate_sample(pending, message, &result);
    ptp_exchange_cancel(state);
    if (valid) {
        *sample = result;
    }
    return valid;
}
