/* From firmware/:
 * cc -std=c11 -Wall -Wextra -Werror -pedantic -Imain \
 *     main/ptp_codec.c tests/test_ptp_codec.c -o /tmp/test_ptp_codec
 * /tmp/test_ptp_codec
 */
#include "ptp_codec.h"

#include <assert.h>
#include <string.h>

static const ptp_port_identity_t source = {
    {0x13, 0x00, 0xab, 0xff, 0xfe, 0xcd, 0x00, 0xef}, 0x0123,
};
static const ptp_port_identity_t requester = {
    {0x02, 0x10, 0x20, 0xff, 0xfe, 0x30, 0x40, 0x50}, 0x4567,
};

static const uint8_t sync_packet[] = {
    0x00, 0x02, 0x00, 0x2c, 0x00, 0x00, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x80, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x13, 0x00, 0xab, 0xff,
    0xfe, 0xcd, 0x00, 0xef, 0x01, 0x23, 0xbe, 0xef,
    0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t follow_up_packet[] = {
    0x08, 0x12, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0x80, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x13, 0x00, 0xab, 0xff,
    0xfe, 0xcd, 0x00, 0xef, 0x01, 0x23, 0xbe, 0xef,
    0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x12, 0x34,
};

static const uint8_t delay_resp_packet[] = {
    0x09, 0x12, 0x00, 0x36, 0x07, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x13, 0x00, 0xab, 0xff,
    0xfe, 0xcd, 0x00, 0xef, 0x01, 0x23, 0x99, 0x88,
    0x03, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x3b, 0x9a, 0xc9, 0xff,
    0x02, 0x10, 0x20, 0xff, 0xfe, 0x30, 0x40, 0x50, 0x45, 0x67,
};

static void write_be(uint8_t *bytes, size_t count, uint64_t value)
{
    while (count != 0) {
        bytes[--count] = (uint8_t)value;
        value >>= 8;
    }
}

static void test_decode(void)
{
    ptp_message_t message;
    assert(ptp_decode(sync_packet, sizeof(sync_packet), PTP_DOMAIN, &message));
    assert(message.type == PTP_SYNC && message.sequence_id == 0xbeef);
    assert(ptp_port_equal(&message.source, &source));
    assert(message.correction_scaled_ns == 98304 && message.timestamp_ns == 0);
    assert(ptp_port_equal(&message.requesting_port, &(ptp_port_identity_t){0}));

    assert(ptp_decode(follow_up_packet, sizeof(follow_up_packet), PTP_DOMAIN, &message));
    assert(message.type == PTP_FOLLOW_UP && message.sequence_id == 0xbeef);
    assert(ptp_port_equal(&message.source, &source));
    assert(message.correction_scaled_ns == -98304 && message.timestamp_ns == INT64_C(2000004660));
    assert(ptp_port_equal(&message.requesting_port, &(ptp_port_identity_t){0}));

    assert(!ptp_decode(delay_resp_packet, sizeof(delay_resp_packet), PTP_DOMAIN, &message));
    assert(ptp_decode(delay_resp_packet, sizeof(delay_resp_packet), 7, &message));
    assert(message.type == PTP_DELAY_RESP && message.sequence_id == 0x9988);
    assert(ptp_port_equal(&message.source, &source));
    assert(ptp_port_equal(&message.requesting_port, &requester));
    assert(message.correction_scaled_ns == 1 && message.timestamp_ns == INT64_C(3999999999));
}

static void test_reject_headers(void)
{
    uint8_t packet[sizeof(delay_resp_packet)];
    ptp_message_t message = {.type = PTP_DELAY_RESP, .sequence_id = 0x4321};
    assert(!ptp_decode(NULL, sizeof(sync_packet), PTP_DOMAIN, &message));
    assert(!ptp_decode(sync_packet, sizeof(sync_packet), PTP_DOMAIN, NULL));
    assert(!ptp_decode(sync_packet, sizeof(sync_packet) - 1, PTP_DOMAIN, &message));

    memcpy(packet, delay_resp_packet, sizeof(packet));
    for (size_t size = 0; size < sizeof(packet); ++size) {
        write_be(packet + 2, 2, size);
        assert(!ptp_decode(packet, size, 7, &message));
    }
    memcpy(packet, sync_packet, sizeof(sync_packet));
    assert(!ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    packet[3] = 43;
    assert(!ptp_decode(packet, 43, PTP_DOMAIN, &message));
    packet[0] = 0x08;
    assert(!ptp_decode(packet, 43, PTP_DOMAIN, &message));

    memcpy(packet, sync_packet, sizeof(sync_packet));
    packet[0] = 0x10;  // Non-default transportSpecific.
    assert(!ptp_decode(packet, sizeof(sync_packet), PTP_DOMAIN, &message));
    packet[0] = 0x0b;  // Announce, not needed by this codec.
    assert(!ptp_decode(packet, sizeof(sync_packet), PTP_DOMAIN, &message));
    packet[0] = 0;
    packet[1] = 0x13;
    assert(!ptp_decode(packet, sizeof(sync_packet), PTP_DOMAIN, &message));
    packet[1] = 2;
    packet[6] = 0;
    packet[7] = 2;  // Wrong flag byte for twoStepFlag.
    assert(!ptp_decode(packet, sizeof(sync_packet), PTP_DOMAIN, &message));
    assert(message.type == PTP_DELAY_RESP && message.sequence_id == 0x4321);
}

static void test_tlvs(void)
{
    const uint8_t tlvs[] = {0x20, 0x00, 0x00, 0x02, 0xab, 0xcd, 0x20, 0x01, 0x00, 0x00};
    uint8_t packet[sizeof(follow_up_packet) + sizeof(tlvs)];
    ptp_message_t message;
    memcpy(packet, follow_up_packet, sizeof(follow_up_packet));
    memcpy(packet + sizeof(follow_up_packet), tlvs, sizeof(tlvs));
    write_be(packet + 2, 2, sizeof(packet));
    assert(ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    assert(message.timestamp_ns == INT64_C(2000004660));

    packet[sizeof(packet) - 1] = 2;  // Second TLV value is missing.
    assert(!ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    write_be(packet + 2, 2, sizeof(packet) - 1);
    assert(!ptp_decode(packet, sizeof(packet) - 1, PTP_DOMAIN, &message));
    write_be(packet + 2, 2, sizeof(follow_up_packet) + 5);
    packet[sizeof(follow_up_packet) + 3] = 1;  // Odd TLV value length.
    assert(!ptp_decode(packet, sizeof(follow_up_packet) + 5, PTP_DOMAIN, &message));
}

static void test_timestamp_and_correction_limits(void)
{
    uint8_t packet[sizeof(follow_up_packet)];
    ptp_message_t message;
    memcpy(packet, follow_up_packet, sizeof(packet));
    write_be(packet + 34, 6, UINT64_C(9223372036));
    write_be(packet + 40, 4, UINT64_C(854775807));
    write_be(packet + 8, 8, UINT64_C(0x8000000000000000));
    assert(ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    assert(message.timestamp_ns == INT64_MAX && message.correction_scaled_ns == INT64_MIN);

    write_be(packet + 8, 8, UINT64_C(0x7fffffffffffffff));
    assert(ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    assert(message.correction_scaled_ns == INT64_MAX);
    write_be(packet + 40, 4, UINT64_C(854775808));
    assert(!ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    write_be(packet + 34, 6, UINT64_C(0xffffffffffff));
    write_be(packet + 40, 4, 0);
    assert(!ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
    write_be(packet + 34, 6, 0);
    write_be(packet + 40, 4, UINT64_C(1000000000));
    assert(!ptp_decode(packet, sizeof(packet), PTP_DOMAIN, &message));
}

static void test_port_identities(void)
{
    const ptp_port_identity_t invalid[] = {
        {{0}, 1},
        {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 1},
        {{1}, 0},
        {{1}, UINT16_MAX},
    };
    uint8_t packet[sizeof(delay_resp_packet)];
    ptp_message_t message;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        memcpy(packet, delay_resp_packet, sizeof(packet));
        memcpy(packet + 20, invalid[i].clock_id, 8);
        write_be(packet + 28, 2, invalid[i].port_number);
        assert(!ptp_decode(packet, sizeof(packet), 7, &message));
        memcpy(packet, delay_resp_packet, sizeof(packet));
        memcpy(packet + 44, invalid[i].clock_id, 8);
        write_be(packet + 52, 2, invalid[i].port_number);
        assert(!ptp_decode(packet, sizeof(packet), 7, &message));
        assert(ptp_encode_delay_req(packet, sizeof(packet), 7, &invalid[i], 0) == 0);
    }

    ptp_port_identity_t other = source;
    assert(ptp_port_equal(&source, &other));
    ++other.port_number;
    assert(!ptp_port_equal(&source, &other));
    other = source;
    other.clock_id[7] ^= 1;
    assert(!ptp_port_equal(&source, &other));
    assert(!ptp_port_equal(&source, NULL));
}

static void test_delay_req(void)
{
    const uint8_t expected[] = {
        0x01, 0x02, 0x00, 0x2c, 0x07, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x02, 0x10, 0x20, 0xff,
        0xfe, 0x30, 0x40, 0x50, 0x45, 0x67, 0xab, 0xcd,
        0x01, 0x7f,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    uint8_t buffer[PTP_DELAY_REQ_SIZE + 2];
    memset(buffer, 0xff, sizeof(buffer));
    assert(ptp_encode_delay_req(buffer + 1, PTP_DELAY_REQ_SIZE - 1, 7, &requester, 0xabcd) == 0);
    assert(ptp_encode_delay_req(buffer + 1, PTP_DELAY_REQ_SIZE, 7, NULL, 0xabcd) == 0);
    assert(ptp_encode_delay_req(NULL, PTP_DELAY_REQ_SIZE, 7, &requester, 0xabcd) == 0);
    for (size_t i = 0; i < sizeof(buffer); ++i) {
        assert(buffer[i] == 0xff);
    }
    assert(ptp_encode_delay_req(buffer + 1, sizeof(buffer) - 1, 7, &requester, 0xabcd) == sizeof(expected));
    assert(memcmp(buffer + 1, expected, sizeof(expected)) == 0);
    assert(buffer[0] == 0xff && buffer[sizeof(buffer) - 1] == 0xff);
}

int main(void)
{
    test_decode();
    test_reject_headers();
    test_tlvs();
    test_timestamp_and_correction_limits();
    test_port_identities();
    test_delay_req();
    return 0;
}
