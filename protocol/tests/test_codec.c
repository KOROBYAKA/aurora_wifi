#include "protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static void check_fields(const protocol_message_t *actual,
                         const protocol_message_t *expected)
{
    CHECK(actual->type == expected->type);
    switch (expected->type) {
    case PROTOCOL_REG_REQ:
    case PROTOCOL_REINIT:
        break;
    case PROTOCOL_ACK:
        CHECK(actual->body.acked_type == expected->body.acked_type);
        break;
    case PROTOCOL_START_TEST:
        CHECK(actual->body.start_test.start_delay_ms == expected->body.start_test.start_delay_ms);
        CHECK(actual->body.start_test.duration_s == expected->body.start_test.duration_s);
        CHECK(actual->body.start_test.packet_rate_hz == expected->body.start_test.packet_rate_hz);
        CHECK(actual->body.start_test.packet_size_bytes == expected->body.start_test.packet_size_bytes);
        break;
    case PROTOCOL_TEST_DATA:
        CHECK(actual->body.test_data.length == expected->body.test_data.length);
        CHECK(actual->body.test_data.seq_id == expected->body.test_data.seq_id);
        CHECK(actual->body.test_data.tx_tsf_us == expected->body.test_data.tx_tsf_us);
        CHECK(actual->body.test_data.sta_tag == expected->body.test_data.sta_tag);
        break;
    case PROTOCOL_TEST_DONE:
        CHECK(actual->body.test_done.generated == expected->body.test_done.generated);
        CHECK(actual->body.test_done.submitted == expected->body.test_done.submitted);
        break;
    }
}

static void check_decode_rejected(const uint8_t *wire, size_t length)
{
    protocol_message_t decoded = {
        .type = PROTOCOL_TEST_DONE, .body.test_done = { 7, 5 }
    };
    unsigned char before[sizeof(decoded)];
    memcpy(before, &decoded, sizeof(before));
    CHECK(!protocol_decode(wire, length, &decoded));
    CHECK(memcmp(before, &decoded, sizeof(before)) == 0);
}

static void check_golden(const protocol_message_t *message, const uint8_t *wire,
                         size_t length)
{
    uint8_t buffer[32];
    protocol_message_t decoded;
    CHECK(length < sizeof(buffer));

    memset(buffer, 0xa5, sizeof(buffer));
    CHECK(protocol_encode(message, buffer, length) == length);
    CHECK(memcmp(buffer, wire, length) == 0);
    CHECK(buffer[length] == 0xa5);
    CHECK(protocol_decode(wire, length, &decoded));
    check_fields(&decoded, message);

    uint8_t before[sizeof(buffer)];
    memset(before, 0xa5, sizeof(before));
    memcpy(buffer, before, sizeof(buffer));
    for (size_t short_length = 0; short_length < length; ++short_length) {
        CHECK(protocol_encode(message, buffer, short_length) == 0);
        CHECK(memcmp(before, buffer, sizeof(before)) == 0);
        check_decode_rejected(wire, short_length);
    }
    CHECK(protocol_encode(message, buffer, sizeof(buffer)) == length);
    CHECK(buffer[length] == 0xa5);
    buffer[length] = 0;
    check_decode_rejected(buffer, length + 1);

    memcpy(buffer, wire, length);
    const uint8_t bad_versions[] = { 0, 1, 2, 0xff };
    for (size_t i = 0; i < sizeof(bad_versions); ++i) {
        buffer[0] = bad_versions[i];
        check_decode_rejected(buffer, length);
    }
}

/* Canonical START_TEST from docs/protocol.md: delay 2000 ms, duration 60 s,
 * rate 100 Hz, packet size 128 B. */
static const uint8_t canonical_start_wire[] = {
    0x03, 0x06, 0x00, 0x00, 0x07, 0xD0, 0x00, 0x3C, 0x00, 0x64, 0x00, 0x80
};
static const protocol_message_t canonical_start_message = {
    .type = PROTOCOL_START_TEST,
    .body.start_test = { 2000, 60, 100, 128 }
};

static const uint8_t start_wire[] = {
    0x03, 0x06, 0x01, 0x02, 0x03, 0x04, 0x01, 0x23, 0x04, 0x56, 0x07, 0x89
};
static const protocol_message_t start_message = {
    .type = PROTOCOL_START_TEST,
    .body.start_test = { UINT32_C(0x01020304), 0x0123, 0x0456, 0x0789 }
};

static const uint8_t data_wire[] = {
    0x03, 0x08, 0x00, 0x03, 0x89, 0xab, 0xcd, 0xef,
    0xfe, 0xfd, 0xfc, 0xfb, 0xfa, 0xf9, 0xf8, 0xf8,
    0x01, 0x00, 0x00, 0x00
};
static const protocol_message_t data_message = {
    .type = PROTOCOL_TEST_DATA,
    .body.test_data = { 3, UINT32_C(0x89abcdef), UINT64_C(0xfefdfcfbfaf9f8f8), 0x01 }
};

static const uint8_t done_wire[] = {
    0x03, 0x09, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10,
    0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef
};
static const protocol_message_t done_message = {
    .type = PROTOCOL_TEST_DONE,
    .body.test_done = { UINT64_C(0xfedcba9876543210), UINT64_C(0x0123456789abcdef) }
};

static void test_canonical_start(void)
{
    /* Golden byte string from the specification. */
    uint8_t buffer[PROTOCOL_START_TEST_SIZE];
    protocol_message_t decoded;
    CHECK(protocol_encode(&canonical_start_message, buffer, sizeof(buffer)) == sizeof(buffer));
    CHECK(memcmp(buffer, canonical_start_wire, sizeof(buffer)) == 0);
    CHECK(protocol_decode(canonical_start_wire, sizeof(canonical_start_wire), &decoded));
    check_fields(&decoded, &canonical_start_message);

    const uint8_t canonical_ack[] = { 0x03, 0x02, 0x06 };
    uint8_t ack_buffer[PROTOCOL_ACK_SIZE];
    const protocol_message_t ack = {
        .type = PROTOCOL_ACK, .body.acked_type = PROTOCOL_START_TEST
    };
    CHECK(protocol_encode(&ack, ack_buffer, sizeof(ack_buffer)) == sizeof(ack_buffer));
    CHECK(memcmp(ack_buffer, canonical_ack, sizeof(ack_buffer)) == 0);
}

static void test_golden(void)
{
    const uint8_t reg_wire[] = { 0x03, 0x01 };
    const uint8_t reinit_wire[] = { 0x03, 0x0c };
    check_golden(&(protocol_message_t){ .type = PROTOCOL_REG_REQ },
                 reg_wire, sizeof(reg_wire));
    check_golden(&(protocol_message_t){ .type = PROTOCOL_REINIT },
                 reinit_wire, sizeof(reinit_wire));

    const struct {
        protocol_message_type_t type;
        uint8_t id;
    } acks[] = {
        { PROTOCOL_REG_REQ, 0x01 },
        { PROTOCOL_START_TEST, 0x06 }, { PROTOCOL_TEST_DONE, 0x09 }
    };
    for (size_t i = 0; i < sizeof(acks) / sizeof(acks[0]); ++i) {
        const uint8_t ack_wire[] = { 0x03, 0x02, acks[i].id };
        check_golden(&(protocol_message_t){ .type = PROTOCOL_ACK,
                                            .body.acked_type = acks[i].type },
                     ack_wire, sizeof(ack_wire));
    }

    check_golden(&start_message, start_wire, sizeof(start_wire));
    check_golden(&canonical_start_message, canonical_start_wire, sizeof(canonical_start_wire));
    check_golden(&data_message, data_wire, sizeof(data_wire));
    check_golden(&done_message, done_wire, sizeof(done_wire));

    const uint8_t zero_done_wire[18] = { 0x03, 0x09 };
    check_golden(&(protocol_message_t){ .type = PROTOCOL_TEST_DONE,
                                        .body.test_done = { 0, 0 } },
                 zero_done_wire, sizeof(zero_done_wire));
}

static void test_rejected_ids(void)
{
    protocol_message_t decoded;
    for (unsigned id = 0; id <= UINT8_MAX; ++id) {
        uint8_t wire[18] = { 0x03, (uint8_t)id };
        switch (id) {
        case 0x01: case 0x02: case 0x06: case 0x08: case 0x09: case 0x0c:
            break;
        default:
            CHECK(!protocol_decode(wire, 2, &decoded));
            CHECK(protocol_encode(&(protocol_message_t){ .type = (protocol_message_type_t)id },
                                  wire, sizeof(wire)) == 0);
            break;
        }

        if (id != 0x01 && id != 0x06 && id != 0x09) {
            wire[1] = 0x02;
            wire[2] = (uint8_t)id;
            CHECK(!protocol_decode(wire, 3, &decoded));
            CHECK(protocol_encode(&(protocol_message_t){
                                      .type = PROTOCOL_ACK,
                                      .body.acked_type = (protocol_message_type_t)id },
                                  wire, sizeof(wire)) == 0);
        }
    }
}

static void test_invalid_start_fields(void)
{
    protocol_message_t decoded;
    uint8_t buffer[PROTOCOL_START_TEST_SIZE];
    const struct {
        size_t offset;
        size_t width;
        uint32_t value;
    } invalid[] = {
        { 2, 4, 0 },           /* start_delay_ms == 0 */
        { 6, 2, 0 },           /* duration_s == 0 */
        { 8, 2, 0 },           /* packet_rate_hz == 0 */
        { 10, 2, 16 },         /* packet_size below fixed header */
        { 10, 2, 65508 },      /* packet_size above max UDP payload */
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        protocol_message_t message = canonical_start_message;
        switch (invalid[i].offset) {
        case 2:  message.body.start_test.start_delay_ms   = invalid[i].value; break;
        case 6:  message.body.start_test.duration_s       = (uint16_t)invalid[i].value; break;
        case 8:  message.body.start_test.packet_rate_hz   = (uint16_t)invalid[i].value; break;
        case 10: message.body.start_test.packet_size_bytes= (uint16_t)invalid[i].value; break;
        }
        CHECK(!protocol_start_test_valid(&message.body.start_test));
        CHECK(protocol_encode(&message, buffer, sizeof(buffer)) == 0);
        memcpy(buffer, canonical_start_wire, sizeof(buffer));
        for (size_t b = 0; b < invalid[i].width; ++b) {
            buffer[invalid[i].offset + b] =
                (uint8_t)(invalid[i].value >> (8 * (invalid[i].width - 1 - b)));
        }
        CHECK(!protocol_decode(buffer, sizeof(buffer), &decoded));
    }
}

static void test_invalid_data_fields(void)
{
    uint8_t buffer[sizeof(data_wire)];
    /* Nonzero padding byte. */
    memcpy(buffer, data_wire, sizeof(data_wire));
    buffer[17] = 1;
    check_decode_rejected(buffer, sizeof(data_wire));
    buffer[17] = 0;
    buffer[sizeof(data_wire) - 1] = 1;
    check_decode_rejected(buffer, sizeof(data_wire));

    /* Length mismatch. */
    memcpy(buffer, data_wire, sizeof(data_wire));
    buffer[3] = 2;
    check_decode_rejected(buffer, sizeof(data_wire));
    buffer[3] = 4;
    check_decode_rejected(buffer, sizeof(data_wire));

    /* Zero tx_tsf_us is invalid. */
    memcpy(buffer, data_wire, sizeof(data_wire));
    memset(buffer + 8, 0, 8);
    check_decode_rejected(buffer, sizeof(data_wire));

    protocol_message_t message = data_message;
    message.body.test_data.tx_tsf_us = 0;
    uint8_t encode_buffer[sizeof(data_wire)];
    CHECK(protocol_encode(&message, encode_buffer, sizeof(encode_buffer)) == 0);
}

static void test_invalid_done_fields(void)
{
    uint8_t buffer[sizeof(done_wire)];
    protocol_message_t decoded;
    protocol_message_t message = done_message;
    message.body.test_done.generated = done_message.body.test_done.submitted;
    message.body.test_done.submitted = done_message.body.test_done.generated;
    CHECK(protocol_encode(&message, buffer, sizeof(buffer)) == 0);
    memcpy(buffer, done_wire, sizeof(done_wire));
    memcpy(buffer + 2, done_wire + 10, 8);
    memcpy(buffer + 10, done_wire + 2, 8);
    CHECK(!protocol_decode(buffer, sizeof(done_wire), &decoded));
}

static void test_unsigned_boundaries(void)
{
    const struct {
        uint32_t delay;
        uint8_t bytes[4];
    } delays[] = {
        { 1,          { 0, 0, 0, 1 } },
        { UINT32_MAX, { 0xff, 0xff, 0xff, 0xff } },
        { 0x80000000u, { 0x80, 0, 0, 0 } },
    };
    const uint8_t min_fields[] = { 0x00, 0x01, 0x00, 0x01, 0x00, 0x11 };
    const uint8_t max_fields[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xe3 };
    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        uint8_t start[12] = { 0x03, 0x06 };
        protocol_message_t message = {
            .type = PROTOCOL_START_TEST,
            .body.start_test = { delays[i].delay, 1, 1, 17 }
        };
        memcpy(start + 2, delays[i].bytes, 4);
        memcpy(start + 6, min_fields, sizeof(min_fields));
        CHECK(protocol_start_test_valid(&message.body.start_test));
        check_golden(&message, start, sizeof(start));

        message.body.start_test.duration_s = UINT16_MAX;
        message.body.start_test.packet_rate_hz = UINT16_MAX;
        message.body.start_test.packet_size_bytes = 65507;
        memcpy(start + 6, max_fields, sizeof(max_fields));
        CHECK(protocol_start_test_valid(&message.body.start_test));
        check_golden(&message, start, sizeof(start));
    }

    /* TX TSF boundaries for TEST_DATA: zero rejected, max accepted. */
    const struct {
        uint64_t value;
        uint8_t bytes[8];
        bool valid;
    } timestamps[] = {
        { UINT64_C(0x8000000000000000), { 0x80, 0, 0, 0, 0, 0, 0, 0 }, true },
        { UINT64_C(0x7fffffffffffffff), { 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, true },
        { UINT64_MAX, { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, true },
        { 0,          { 0, 0, 0, 0, 0, 0, 0, 0 }, false }
    };
    for (size_t i = 0; i < sizeof(timestamps) / sizeof(timestamps[0]); ++i) {
        uint8_t data[17] = { 0x03, 0x08, 0, 0, 0xff, 0xff, 0xff, 0xff };
        protocol_message_t message = {
            .type = PROTOCOL_TEST_DATA,
            .body.test_data = { 0, UINT32_MAX, timestamps[i].value, 0x00 }
        };
        memcpy(data + 8, timestamps[i].bytes, 8);
        if (timestamps[i].valid) {
            check_golden(&message, data, sizeof(data));
        } else {
            uint8_t buffer[17];
            CHECK(protocol_encode(&message, buffer, sizeof(buffer)) == 0);
            check_decode_rejected(data, sizeof(data));
        }
    }
}

static void test_max_payload(void)
{
    static uint8_t buffer[65508];
    protocol_message_t message = data_message;
    protocol_message_t decoded;
    message.body.test_data.length = 65507 - PROTOCOL_TEST_DATA_HEADER_SIZE;
    message.body.test_data.sta_tag = 0xff;
    memset(buffer, 0xa5, sizeof(buffer));
    CHECK(protocol_encode(&message, buffer, 65506) == 0);
    CHECK(protocol_encode(&message, buffer, 65507) == 65507);
    CHECK(buffer[2] == 0xff && buffer[3] == 0xd2);
    CHECK(buffer[16] == 0xff);
    CHECK(buffer[65507] == 0xa5);
    for (size_t i = 17; i < 65507; ++i) {
        CHECK(buffer[i] == 0);
    }
    CHECK(protocol_decode(buffer, 65507, &decoded));
    check_fields(&decoded, &message);

    message.body.test_data.length++;
    CHECK(protocol_encode(&message, buffer, sizeof(buffer)) == 0);
    message.body.test_data.length = UINT16_MAX;
    CHECK(protocol_encode(&message, buffer, sizeof(buffer)) == 0);
    buffer[3] = 0xd3;
    buffer[65507] = 0;
    CHECK(!protocol_decode(buffer, sizeof(buffer), &decoded));
}

int main(void)
{
    protocol_message_t decoded;
    uint8_t buffer[sizeof(canonical_start_wire)];
    CHECK(!protocol_start_test_valid(NULL));
    CHECK(protocol_encode(NULL, buffer, sizeof(buffer)) == 0);
    CHECK(protocol_encode(&canonical_start_message, NULL, sizeof(buffer)) == 0);
    CHECK(!protocol_decode(NULL, sizeof(buffer), &decoded));
    CHECK(!protocol_decode(buffer, sizeof(buffer), NULL));

    test_canonical_start();
    test_golden();
    test_rejected_ids();
    test_invalid_start_fields();
    test_invalid_data_fields();
    test_invalid_done_fields();
    test_unsigned_boundaries();
    test_max_payload();
    puts("codec tests passed");
    return EXIT_SUCCESS;
}
