# Measurement Protocol v1

Status: Draft

## 1. Transport

| Parameter | Value |
|---|---|
| Transport | UDP/IPv4, unicast and broadcast |
| Server port | 8080 |
| STA port | 5050 |
| Socket | One application UDP socket per endpoint |
| Framing | One message per UDP datagram |
| STA identification | Source IPv4 address |
| Byte order | Big-endian |
| Integer representation | `uN`: unsigned; `iN`: signed two's complement |

Control messages use Stop-and-Wait. Measurement data is transmitted without application-level ACK or retransmission. PTP communication is independent of this protocol. One server run corresponds to one experiment.

## 2. Common header

All messages use the common header. Fields are serialized without implicit padding.

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 0 | `version` | u8 (1) | 1 |
| 1 | `msg_type` | u8 | 1 |

Common header size: 2 B. Message-specific fields follow the common header.

## 3. Message types

Payload fields are serialized in the listed order. Sizes include the common header.

| ID | Message | Direction | Payload | Total size (B) | ACK required |
|---|---|---|---|---:|---|
| 0x01 | `REG_REQ` | STA → Server | — | 2 | Yes |
| 0x02 | `ACK` | Bidirectional | `acked_type:u8` | 3 | No |
| 0x04 | `PTP_SYNC_DONE` | STA → Server | — | 2 | Yes |
| 0x06 | `START_TEST` | Server → STA | `start_time_ns:i64`, `duration_s:u16`, `packet_rate_hz:u16`, `packet_size_bytes:u16` | 16 | Yes |
| 0x08 | `TEST_DATA` | STA → Server | `length:u16`, `seq_id:u32`, `tx_timestamp_ns:i64`, `padding` | 16 + L | No |
| 0x09 | `TEST_DONE` | STA → Server | `generated:u64`, `submitted:u64` | 18 | Yes |
| 0x0A | `STOP_TEST` | Server → STA | — | 2 | Yes |
| 0x0C | `REINIT` | Server → STA | — | 2 | No |

All other message IDs are reserved. L denotes `TEST_DATA.length`. Message IDs are provisional until v1 is finalized.

## 4. Message formats

All offsets are relative to the beginning of the UDP payload.

### REG_REQ, PTP_SYNC_DONE, STOP_TEST, REINIT

Common header only (2 B); no additional fields.

### ACK (0x02)

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `acked_type` | u8 | 1 | Message type being acknowledged |

Total size: 3 B. ACK confirms acceptance of a reliable control message. Only message types requiring ACK may be acknowledged.

### START_TEST (0x06)

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `start_time_ns` | i64 | 8 | Absolute start time, ns since Unix epoch in the server `CLOCK_REALTIME` domain |
| 10 | `duration_s` | u16 | 2 | Test duration, seconds; 1–65535 |
| 12 | `packet_rate_hz` | u16 | 2 | Generated packets per second per STA; 1–65535 |
| 14 | `packet_size_bytes` | u16 | 2 | Maximum complete `TEST_DATA` UDP payload size, including all headers and padding |

Total size: 16 B. Valid packet size: 16–65507 B, subject to path MTU and platform limits. Fixed-size tests use `packet_size_bytes` for every packet.

### TEST_DATA (0x08)

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 0 | `version` | u8 | 1 |
| 1 | `msg_type` | u8 (0x08) | 1 |
| 2 | `length` | u16 | 2 |
| 4 | `seq_id` | u32 | 4 |
| 8 | `tx_timestamp_ns` | i64 | 8 |
| 16 | `padding` | byte array | L |

Fixed header size: 16 B. Total UDP payload size: N = 16 + L.

- `length`: number of padding bytes, excluding the fixed header; zero is valid.
- `seq_id`: starts at 0 per STA per test; increments for every generated packet, including failed UDP submissions. No wraparound within a test.
- `tx_timestamp_ns`: PTP-synchronized timestamp sampled immediately before UDP submission, in ns since Unix epoch in the server `CLOCK_REALTIME` domain.
- `padding`: zero-filled; size may vary per packet.
- Actual UDP payload size must equal `16 + length` and must not exceed `packet_size_bytes` or the UDP/IPv4 limit.
- No application-level ACK or retransmission.

### TEST_DONE (0x09)

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `generated` | u64 | 8 | Number of generated test packets |
| 10 | `submitted` | u64 | 8 | Number of packets successfully submitted to the local UDP stack |

Total size: 18 B. `submitted` must not exceed `generated`. Counters are final and remain unchanged during retransmission.

## 5. STA protocol states

| State | Behaviour | Transition condition |
|---|---|---|
| `IDLE` | Initialize network and application socket | Network and socket ready |
| `REGISTERING` | Send `REG_REQ`; wait for ACK | `ACK(REG_REQ)` received |
| `SYNCHRONIZING` | Start independent PTP synchronization; upon success send `PTP_SYNC_DONE`; wait for ACK | `ACK(PTP_SYNC_DONE)` received |
| `READY` | Wait for test configuration | Valid `START_TEST` accepted and ACK sent |
| `ARMED` | Wait for scheduled start time | Start time reached |
| `RUNNING` | Generate and transmit `TEST_DATA` | Test duration expired or `STOP_TEST` accepted |
| `FINISHED` | Stop generation; send `TEST_DONE`; wait for ACK | `ACK(TEST_DONE)` received; return to `READY` |
| `ERROR` | Reserved | Not implemented in v1 |

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> REGISTERING: Network ready
    REGISTERING --> SYNCHRONIZING: ACK(REG_REQ)
    SYNCHRONIZING --> READY: ACK(PTP_SYNC_DONE)
    READY --> ARMED: START_TEST accepted / ACK sent
    ARMED --> RUNNING: Start time reached
    ARMED --> FINISHED: STOP_TEST
    RUNNING --> FINISHED: Duration expired or STOP_TEST
    FINISHED --> READY: ACK(TEST_DONE)
```

`REINIT` is accepted in any state and resets the STA to `IDLE`. `STOP_TEST` is acknowledged when accepted; in `ARMED` it cancels scheduled generation. A duplicate accepted `START_TEST` is acknowledged without rescheduling or restarting, including after return to `READY`. A new experiment requires `REINIT`. Protocol states are not transmitted as fields in v1.

## 6. Server protocol states

| State | Behaviour | Transition condition |
|---|---|---|
| `WAITING_FOR_ALL_STA` | Register the expected number of STAs | All expected STAs registered |
| `WAITING_FOR_SYNC` | Wait for PTP readiness | All expected STAs synchronized |
| `CONFIGURING` | Generate test configuration; send `START_TEST` to each STA; wait for ACKs | All `START_TEST` ACKs received |
| `ARMED` | Wait for scheduled start time | Start time reached |
| `RUNNING` | Receive test packets and final counters; continue through RX grace period | RX grace period expired |
| `FINISHED` | Finalize reception; drain logger queue; save results | End of server run |
| `ERROR` | Reserved | Not implemented in v1 |

```mermaid
stateDiagram-v2
    [*] --> WAITING_FOR_ALL_STA: Broadcast REINIT
    WAITING_FOR_ALL_STA --> WAITING_FOR_SYNC: All STAs registered
    WAITING_FOR_SYNC --> CONFIGURING: All STAs synchronized
    CONFIGURING --> ARMED: All START_TEST ACKs received
    ARMED --> RUNNING: Start time reached
    RUNNING --> FINISHED: RX grace period expired
    FINISHED --> [*]
```

The server maintains per-STA registration, synchronization, configuration and completion status independently of its global state. `PTP_SYNC_DONE` may be accepted during `WAITING_FOR_ALL_STA`. Duplicate reliable messages must be acknowledged independently of the current global state if previously accepted.

## 7. Message sequence

```mermaid
sequenceDiagram
    participant S as Server
    participant C as STA
    S->>C: REINIT (broadcast)
    Note over C: IDLE
    C->>S: REG_REQ
    S->>C: ACK(REG_REQ)
    Note over C: SYNCHRONIZING
    Note over C: Independent PTP exchange
    C->>S: PTP_SYNC_DONE
    S->>C: ACK(PTP_SYNC_DONE)
    Note over C: READY
    Note over S: Wait for all STAs
    S->>C: START_TEST
    C->>S: ACK(START_TEST)
    Note over C,S: ARMED
    Note over C,S: Scheduled start time reached
    loop Test duration
        C->>S: TEST_DATA
    end
    C->>S: TEST_DONE
    S->>C: ACK(TEST_DONE)
    Note over C: READY
    Note over S: RX grace period
    Note over S: FINISHED
```

The server may send `STOP_TEST` to cancel an armed or running test. STA acknowledges `STOP_TEST`, stops or cancels generation, and reports final counters via `TEST_DONE`.

## 8. Reliability and exchange rules

| Parameter | Value |
|---|---|
| Mechanism | Stop-and-Wait |
| Retry interval | 2000 ms |
| Outstanding reliable messages | One per peer per sending direction |
| ACK matching | Source IP and `acked_type` |
| Retry limit | Not defined |

- Reliable messages are retransmitted with unchanged payload after retry timeout until acknowledged.
- ACK is sent only after the message is accepted. ACK messages are never acknowledged.
- Unexpected or duplicate ACKs are ignored. Only the expected ACK clears the pending message.
- Previously accepted reliable messages are acknowledged again without repeating their effects. Keep sufficient acceptance history until `REINIT` (STA) or the end of the server run.
- Duplicate `REG_REQ` must not create another registry entry. Duplicate `PTP_SYNC_DONE` must not restart synchronization. Duplicate `START_TEST` must not reschedule or restart generation. Duplicate `TEST_DONE` must not replace or accumulate final counters.
- Invalid or out-of-state new requests are ignored without ACK. A first `START_TEST` must contain valid configuration and a future start time; an already accepted identical retransmission is ACKed regardless of the current time.
- `STOP_TEST` and `REINIT` may interrupt an outstanding exchange. Server cancellation supersedes a pending `START_TEST` for the same STA. `REINIT` clears the pending exchange and acceptance history.
- `ACK`, `TEST_DATA` and `REINIT` are excluded from Stop-and-Wait.
- Configuration deadlines and retry exhaustion handling are not defined in v1.

## 9. REINIT

At startup the server binds its socket and broadcasts `REINIT` to STA UDP port 5050. STA processes `REINIT` regardless of its current protocol state:

- Stop the generator and PTP task.
- Cancel pending timers and reliable messages.
- Clear test configuration, counters and duplicate-message history.
- Enter `IDLE` and restart registration.

Existing Wi-Fi connection and application socket may be retained. No ACK is required; subsequent `REG_REQ` indicates registration. Broadcast delivery is not guaranteed. Repeated broadcasts reset all receiving STAs, including those already registered; automatic broadcast retry policy is not defined.

## 10. Timing and finalization

| Operation | Clock source |
|---|---|
| Retransmission | Monotonic |
| Scheduled test start | PTP-synchronized clock |
| Test duration | Monotonic |
| TX timestamp | PTP-synchronized clock |
| RX timestamp | Server kernel timestamp (`SO_TIMESTAMPNS`) |
| RX grace period | Monotonic |

STA stops generation at test duration expiry or upon `STOP_TEST`. No additional PTP synchronization or clock correction is performed during the test.

Scheduled STA end: `start_time + duration`.

Server RX cutoff: `start_time + duration + rx_grace_period`.

The server acknowledges `TEST_DONE` immediately upon acceptance and continues receiving test data through the RX grace period. At cutoff, the server stops accepting measurement data, drains the logger queue and saves results. Missing final reports are recorded as missing; receipt of all `TEST_DONE` messages is not a prerequisite for finalization.

## 11. Measurement data

| Parameter | Source |
|---|---|
| STA ID | Source IP → server registry |
| Sequence ID | `TEST_DATA.seq_id` |
| TX timestamp | `TEST_DATA.tx_timestamp_ns` |
| RX timestamp | `SO_TIMESTAMPNS` ancillary data |
| Packet size | Actual UDP payload size |
| Generated packets | `TEST_DONE.generated` |
| Submitted packets | `TEST_DONE.submitted` |

One-way application-level latency: `latency_ns = rx_timestamp_ns - tx_timestamp_ns` (signed).

Reject unsupported versions, unknown message types, invalid lengths or field values, and unexpected sources. Accept test data only from participating STAs within the scheduled receive window, including the RX grace period. Reception of valid test data within that window is independent of whether all configuration ACKs have arrived. Duplicate sequence IDs do not count as additional unique received packets.

## 12. Default parameters

| Parameter | Value |
|---|---|
| Protocol version | 1 |
| Server port | 8080 |
| STA port | 5050 |
| Control retry interval | 2 s |
| Start lead time | 5 s (provisional) |
| RX grace period | 2 s (provisional) |
| Test termination | Duration expiry or STOP_TEST (duration-based; provisional) |

## 13. Known limitations

- No configuration deadline or atomic start guarantee. Late configuration ACKs or a missed start time may cause partial execution or leave the server waiting in `CONFIGURING`. Recovery is not defined in v1.
- No heartbeat or `STATE`/`STATUS` messages.
- No session ID or control message ID; stale messages or ACKs of the same type across server runs cannot be reliably distinguished.
- No guaranteed delivery of broadcast `REINIT`.
- No synchronization-loss handling, error recovery or retry exhaustion policy.
- Clock stability during the measurement interval is assumed; PTP synchronization criterion and accuracy are outside the protocol scope.
