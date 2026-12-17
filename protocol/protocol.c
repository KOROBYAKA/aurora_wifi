#include "protocol.h"

#include <string.h>

/* Write the low width bytes in network order; the caller checks buffer bounds. */
static void write_be(uint8_t *buffer, size_t width, uint64_t value)
{
    while (width != 0) {
        buffer[--width] = (uint8_t)value;
        value >>= 8;
    }
}

/* Read up to eight bytes from a checked span, without alignment assumptions. */
static uint64_t read_be(const uint8_t *buffer, size_t width)
{
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) {
        value = (value << 8) | buffer[i];
    }
    return value;
}

/* Decode a two's-complement timestamp without an out-of-range signed cast. */
static int64_t read_i64(const uint8_t *buffer)
{
    uint64_t bits = read_be(buffer, 8);
    if (bits <= INT64_MAX) {
        return (int64_t)bits;
    }
    return -1 - (int64_t)(UINT64_MAX - bits);
}

/* Only reliable control messages can be acknowledged; the FSM checks direction and state. */
static bool acked_type_valid(protocol_message_type_t type)
{
    return type == PROTOCOL_REG_REQ || type == PROTOCOL_PTP_SYNC_DONE ||
           type == PROTOCOL_START_TEST || type == PROTOCOL_TEST_DONE;
}

/* Return the wire size excluding TEST_DATA padding, or zero for an unsupported type. */
static size_t fixed_size(protocol_message_type_t type)
{
    switch (type) {
    case PROTOCOL_REG_REQ:
    case PROTOCOL_PTP_SYNC:
    case PROTOCOL_PTP_SYNC_DONE:
    case PROTOCOL_REINIT:
        return PROTOCOL_HEADER_SIZE;
    case PROTOCOL_ACK:
        return PROTOCOL_ACK_SIZE;
    case PROTOCOL_START_TEST:
        return PROTOCOL_START_TEST_SIZE;
    case PROTOCOL_TEST_DATA:
        return PROTOCOL_TEST_DATA_HEADER_SIZE;
    case PROTOCOL_TEST_DONE:
        return PROTOCOL_TEST_DONE_SIZE;
    default:
        return 0;
    }
}

/* Check wire field ranges only; clock and platform limits are checked by the client. */
bool protocol_start_test_valid(const protocol_start_test_t *config)
{
    return config && config->duration_s > 0 && config->packet_rate_hz > 0 &&
           config->packet_size_bytes >= PROTOCOL_TEST_DATA_HEADER_SIZE &&
           config->packet_size_bytes <= PROTOCOL_MAX_UDP_PAYLOAD;
}

/* Encode one datagram. Return its size, or zero without modifying the buffer on failure. */
size_t protocol_encode(const protocol_message_t *message, uint8_t *buffer,
                       size_t capacity)
{
    if (!message || !buffer) {
        return 0;
    }

    size_t size = fixed_size(message->type);
    if (size == 0 || capacity < size) {
        return 0;
    }

    switch (message->type) {
    case PROTOCOL_ACK:
        if (!acked_type_valid(message->body.acked_type)) {
            return 0;
        }
        buffer[2] = (uint8_t)message->body.acked_type;
        break;
    case PROTOCOL_START_TEST: {
        const protocol_start_test_t *config = &message->body.start_test;
        if (!protocol_start_test_valid(config)) {
            return 0;
        }
        write_be(buffer + 2, 8, (uint64_t)config->start_time_ns);
        write_be(buffer + 10, 2, config->duration_s);
        write_be(buffer + 12, 2, config->packet_rate_hz);
        write_be(buffer + 14, 2, config->packet_size_bytes);
        break;
    }
    case PROTOCOL_TEST_DATA: {
        const protocol_test_data_t *data = &message->body.test_data;
        if (data->length > PROTOCOL_MAX_UDP_PAYLOAD - PROTOCOL_TEST_DATA_HEADER_SIZE ||
            data->length > capacity - size) {
            return 0;
        }
        write_be(buffer + 2, 2, data->length);
        write_be(buffer + 4, 4, data->seq_id);
        write_be(buffer + 8, 8, (uint64_t)data->tx_timestamp_ns);
        buffer[16] = data->sta_tag;
        memset(buffer + size, 0, data->length);
        size += data->length;
        break;
    }
    case PROTOCOL_TEST_DONE: {
        const protocol_test_done_t *done = &message->body.test_done;
        if (done->submitted > done->generated) {
            return 0;
        }
        write_be(buffer + 2, 8, done->generated);
        write_be(buffer + 10, 8, done->submitted);
        break;
    }
    case PROTOCOL_REG_REQ:
    case PROTOCOL_PTP_SYNC:
    case PROTOCOL_PTP_SYNC_DONE:
    case PROTOCOL_REINIT:
        break;
    }

    buffer[0] = PROTOCOL_VERSION;
    buffer[1] = (uint8_t)message->type;
    return size;
}

/* Decode a complete datagram, leaving the output unchanged on failure.
 * Socket truncation and sender validation are handled outside the codec.
 */
bool protocol_decode(const uint8_t *buffer, size_t length,
                     protocol_message_t *message)
{
    if (!buffer || !message || length < PROTOCOL_HEADER_SIZE ||
        length > PROTOCOL_MAX_UDP_PAYLOAD || buffer[0] != PROTOCOL_VERSION) {
        return false;
    }

    protocol_message_t decoded = { .type = (protocol_message_type_t)buffer[1] };
    size_t size = fixed_size(decoded.type);
    if (size == 0 || length < size ||
        (decoded.type != PROTOCOL_TEST_DATA && length != size)) {
        return false;
    }

    switch (decoded.type) {
    case PROTOCOL_ACK:
        decoded.body.acked_type = (protocol_message_type_t)buffer[2];
        if (!acked_type_valid(decoded.body.acked_type)) {
            return false;
        }
        break;
    case PROTOCOL_START_TEST:
        decoded.body.start_test = (protocol_start_test_t){
            .start_time_ns = read_i64(buffer + 2),
            .duration_s = (uint16_t)read_be(buffer + 10, 2),
            .packet_rate_hz = (uint16_t)read_be(buffer + 12, 2),
            .packet_size_bytes = (uint16_t)read_be(buffer + 14, 2)
        };
        if (!protocol_start_test_valid(&decoded.body.start_test)) {
            return false;
        }
        break;
    case PROTOCOL_TEST_DATA: {
        uint16_t padding = (uint16_t)read_be(buffer + 2, 2);
        if (length - size != padding) {
            return false;
        }
        for (size_t i = size; i < length; ++i) {
            if (buffer[i] != 0) {
                return false;
            }
        }
        decoded.body.test_data = (protocol_test_data_t){
            .length = padding,
            .seq_id = (uint32_t)read_be(buffer + 4, 4),
            .tx_timestamp_ns = read_i64(buffer + 8),
            .sta_tag = buffer[16]
        };
        break;
    }
    case PROTOCOL_TEST_DONE:
        decoded.body.test_done = (protocol_test_done_t){
            .generated = read_be(buffer + 2, 8),
            .submitted = read_be(buffer + 10, 8)
        };
        if (decoded.body.test_done.submitted > decoded.body.test_done.generated) {
            return false;
        }
        break;
    case PROTOCOL_REG_REQ:
    case PROTOCOL_PTP_SYNC:
    case PROTOCOL_PTP_SYNC_DONE:
    case PROTOCOL_REINIT:
        break;
    }

    *message = decoded;
    return true;
}
