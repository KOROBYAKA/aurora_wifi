#include "ptp_codec.h"

#include <string.h>

enum {
    PTP_HEADER_SIZE = 34,
    PTP_TIMESTAMP_SIZE = 10,
    PTP_PORT_IDENTITY_SIZE = 10,
    PTP_TIMESTAMP_MESSAGE_SIZE = PTP_HEADER_SIZE + PTP_TIMESTAMP_SIZE,
    PTP_DELAY_RESP_SIZE = PTP_TIMESTAMP_MESSAGE_SIZE + PTP_PORT_IDENTITY_SIZE,
    PTP_DELAY_REQ_TYPE = 1,
    PTP_TWO_STEP_FLAG = 0x02,
    PTP_TLV_HEADER_SIZE = 4,
};

static uint64_t read_be(const uint8_t *bytes, size_t count)
{
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) {
        value = (value << 8) | bytes[i];
    }
    return value;
}

static void write_be16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static int64_t decode_correction(const uint8_t *bytes)
{
    uint64_t raw = read_be(bytes, 8);
    // Avoid an out-of-range unsigned-to-signed conversion for negative values.
    return raw <= (uint64_t)INT64_MAX ? (int64_t)raw : -1 - (int64_t)(UINT64_MAX - raw);
}

static bool decode_timestamp(const uint8_t *bytes, int64_t *timestamp_ns)
{
    const uint64_t ns_per_second = UINT64_C(1000000000);
    uint64_t seconds = read_be(bytes, 6);
    uint64_t nanoseconds = read_be(bytes + 6, 4);
    if (nanoseconds >= ns_per_second ||
        seconds > ((uint64_t)INT64_MAX - nanoseconds) / ns_per_second) {
        return false;
    }
    *timestamp_ns = (int64_t)(seconds * ns_per_second + nanoseconds);
    return true;
}

static bool valid_port(const ptp_port_identity_t *port)
{
    static const uint8_t zero_clock[8] = {0};
    static const uint8_t wildcard_clock[8] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    return port->port_number != 0 && port->port_number != UINT16_MAX &&
           memcmp(port->clock_id, zero_clock, sizeof(zero_clock)) != 0 &&
           memcmp(port->clock_id, wildcard_clock, sizeof(wildcard_clock)) != 0;
}

static bool decode_port(const uint8_t *bytes, ptp_port_identity_t *port)
{
    memcpy(port->clock_id, bytes, sizeof(port->clock_id));
    port->port_number = (uint16_t)read_be(bytes + sizeof(port->clock_id), 2);
    return valid_port(port);
}

static bool valid_tlv_framing(const uint8_t *bytes, size_t size)
{
    while (size != 0) {
        if (size < PTP_TLV_HEADER_SIZE) {
            return false;
        }
        size_t length = (size_t)read_be(bytes + 2, 2);
        if ((length & 1u) != 0 || length > size - PTP_TLV_HEADER_SIZE) {
            return false;
        }
        size_t tlv_size = PTP_TLV_HEADER_SIZE + length;
        bytes += tlv_size;
        size -= tlv_size;
    }
    return true;
}

bool ptp_decode(const uint8_t *bytes, size_t size, uint8_t domain, ptp_message_t *out)
{
    if (!bytes || !out || size < PTP_HEADER_SIZE ||
        (bytes[0] & 0xf0u) != 0 || (bytes[1] & 0x0fu) != 2 ||
        read_be(bytes + 2, 2) != size || bytes[4] != domain) {
        return false;
    }

    uint8_t type = bytes[0] & 0x0fu;
    size_t mandatory_size = PTP_TIMESTAMP_MESSAGE_SIZE;
    switch (type) {
    case PTP_SYNC:
        if ((bytes[6] & PTP_TWO_STEP_FLAG) == 0) {
            return false;
        }
        break;
    case PTP_FOLLOW_UP:
        break;
    case PTP_DELAY_RESP:
        mandatory_size = PTP_DELAY_RESP_SIZE;
        break;
    default:
        return false;
    }
    if (size < mandatory_size ||
        !valid_tlv_framing(bytes + mandatory_size, size - mandatory_size)) {
        return false;
    }

    ptp_message_t message = {
        .type = (ptp_message_type_t)type,
        .sequence_id = (uint16_t)read_be(bytes + 30, 2),
        .correction_scaled_ns = decode_correction(bytes + 8),
    };
    if (!decode_port(bytes + 20, &message.source)) {
        return false;
    }
    // For two-step Sync, the usable origin time comes from Follow_Up.
    if (type != PTP_SYNC &&
        !decode_timestamp(bytes + PTP_HEADER_SIZE, &message.timestamp_ns)) {
        return false;
    }
    if (type == PTP_DELAY_RESP &&
        !decode_port(bytes + PTP_TIMESTAMP_MESSAGE_SIZE, &message.requesting_port)) {
        return false;
    }
    *out = message;
    return true;
}

size_t ptp_encode_delay_req(uint8_t *bytes, size_t capacity, uint8_t domain,
                            const ptp_port_identity_t *source, uint16_t sequence_id)
{
    if (!bytes || capacity < PTP_DELAY_REQ_SIZE || !source || !valid_port(source)) {
        return 0;
    }

    uint8_t packet[PTP_DELAY_REQ_SIZE] = {0};
    packet[0] = PTP_DELAY_REQ_TYPE;
    packet[1] = 2;
    write_be16(packet + 2, PTP_DELAY_REQ_SIZE);
    packet[4] = domain;
    memcpy(packet + 20, source->clock_id, sizeof(source->clock_id));
    write_be16(packet + 28, source->port_number);
    write_be16(packet + 30, sequence_id);
    packet[32] = 1;      // Delay_Req controlField.
    packet[33] = 0x7f;   // Unspecified logMessageInterval.
    memcpy(bytes, packet, sizeof(packet));
    return sizeof(packet);
}

bool ptp_port_equal(const ptp_port_identity_t *a, const ptp_port_identity_t *b)
{
    return a && b && a->port_number == b->port_number &&
           memcmp(a->clock_id, b->clock_id, sizeof(a->clock_id)) == 0;
}
