# Measurement Protocol v3 — TSF

Status: normative implementation target for the TSF migration; code conformance is not yet verified. Both server and firmware must implement this same v3 wire contract. This is incompatible with v2.1.

This document is the authoritative protocol contract. The message-layout diagram and migration tasks are supporting documents; if they disagree, follow this specification and report the discrepancy. Changes to message identifiers, field widths, units, byte offsets or timing semantics must be coordinated between endpoint owners. Use the shared codec in `protocol/`; do not implement a separate server or firmware wire format. See [Conformance tests and byte vectors](protocol_test_vectors.md).

## 1. Transport and parameters

| Parameter | Value |
|---|---|
| Transport | UDP/IPv4 |
| Protocol version | 3 |
| Server UDP port | 8080 |
| STA UDP port | 5050 |
| Framing | One message per UDP datagram |
| Application sockets | One per endpoint |
| STA identification | Source IPv4 address |
| Byte order | Big-endian |
| Integer representation | `uN`: unsigned integer |
| Control retry interval | 2000 ms |
| Start delay | 2000 ms (server default) |
| RX grace period | 2 s (server default) |
| Server network interface | Explicitly selected at startup; must have an IPv4 broadcast address |

`REINIT` and `START_TEST` use the selected interface's IPv4 broadcast address; registration, acknowledgements, test data and final reports use unicast. The server sends from the selected interface's IPv4 address and UDP port 8080. The STA accepts control traffic only from its configured server IPv4 and source port. A new experiment requires `REINIT` or fresh initialization. No separate clock-synchronization protocol is used. STA TSF is obtained through IEEE 802.11 beacon synchronization; no time-of-day clock or server TSF query is required for scheduling.

## 2. Common header and message types

All offsets are relative to the beginning of the UDP payload. No implicit alignment or padding is inserted.

| Offset (B) | Field | Type | Size (B) | Value |
|---:|---|---|---:|---|
| 0 | `version` | u8 | 1 | 3 |
| 1 | `msg_type` | u8 | 1 | Message ID |

Common header size: 2 B. Total message sizes refer to the UDP application payload (including this header, excluding UDP/IP/MAC headers). Encode each field explicitly in big-endian byte order. Do not copy a native C structure into the wire buffer, use its `sizeof` as a wire length, or rely on its compiler-specific alignment.

| ID | Message | Direction | Total size (B) | ACK required |
|---|---|---|---:|---|
| 0x01 | `REG_REQ` | STA → Server | 2 | Yes, reliable |
| 0x02 | `ACK` | Bidirectional | 3 | No |
| 0x06 | `START_TEST` | Server → STA (broadcast) | 12 | Yes, acceptance confirmation only |
| 0x08 | `TEST_DATA` | STA → Server | 17 + L | No |
| 0x09 | `TEST_DONE` | STA → Server | 18 | Yes, reliable |
| 0x0C | `REINIT` | Server → STA (broadcast) | 2 | No |

L is the number of padding bytes in `TEST_DATA`. All unlisted IDs, including former IDs 0x03 and 0x04, are reserved. Do not reuse or renumber existing message IDs.

![Protocol v3 message layouts](protocol_message_layouts.png)

## 3. Message formats

### REG_REQ (0x01) and REINIT (0x0C)

Common header only (2 B).

`REG_REQ` registers a STA whose Wi-Fi connection and TSF are available. `REINIT` restarts the STA lifecycle. No separate readiness exchange is needed. A STA must not submit registration before it has obtained nonzero TSF from the associated AP.

### ACK (0x02)

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 2 | `acked_type` | u8 | 1 |

Total size: 3 B. Valid values of `acked_type`: 0x01, 0x06 and 0x09. ACK confirms acceptance of the indicated control message; it does not guarantee completion of the test.

### START_TEST (0x06)

Shared C message identifier: `PROTOCOL_START_TEST`. The shared `protocol_start_test_t` represents the four fields below with the stated unsigned widths. The in-memory representation is independent of the encoded layout.

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `start_delay_ms` | u32 | 4 | Relative delay from STA reception of this command, 1–4294967295 ms; default 2000 ms |
| 6 | `duration_s` | u16 | 2 | Test duration, 1–65535 seconds |
| 8 | `packet_rate_hz` | u16 | 2 | Generated packets per second per STA, 1–65535 |
| 10 | `packet_size_bytes` | u16 | 2 | Complete TEST_DATA UDP payload, 17–65507 B |

Total encoded UDP application payload size: exactly 12 bytes (2-byte common header + 10-byte message body). `start_delay_ms` is a relative delay in milliseconds, not a TSF value, a Unix timestamp, or an absolute start deadline in nanoseconds. No implicit default is substituted when decoding; zero is invalid. The server explicitly encodes its default of 2000 ms when no alternative is configured. Platform resource and timer limits may be stricter. Fixed-size tests use the configured payload size for every packet.

Canonical example: delay 2000 ms, duration 60 s, rate 100 packets/s, packet size 128 B:

```text
03 06 00 00 07 D0 00 3C 00 64 00 80
```

All endpoints must encode and decode this same byte sequence. The ACK for this command is `03 02 06`.

The server broadcasts one common command after the expected number of STAs has been registered and after attempting the ACK of the last accepted REG_REQ. The command is addressed to the selected interface's IPv4 broadcast address and STA UDP port 5050. Each ready STA derives its own monotonic deadlines from the first accepted reception of that command. The STA acknowledges acceptance after generator preparation and timer arming. Its generation does not wait for acknowledgement delivery or for another server command.

`START_TEST` is not automatically retransmitted. A late retry to a STA that missed the broadcast would create a different start time and invalidate the intended common test window. Missing ACKs are reported as unconfirmed acceptance, not proof that a STA did not start.

### TEST_DATA (0x08)

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 0 | `version` | u8 | 1 |
| 1 | `msg_type` | u8 | 1 |
| 2 | `length` | u16 | 2 |
| 4 | `seq_id` | u32 | 4 |
| 8 | `tx_tsf_us` | u64 | 8 |
| 16 | `sta_tag` | u8 | 1 |
| 17 | `padding` | byte array | L |

Fixed header: 17 B. Total size: `17 + length`.

- `length` counts padding bytes only, 0–65490. For fixed-size tests, `length = packet_size_bytes - 17`.
- `seq_id` begins at zero per STA/test and increments for every generated packet, including failed local submissions. No wraparound within a test.
- `tx_tsf_us` is the current TSF value of the STA's associated Wi-Fi AP, sampled immediately before local UDP submission. The value is unsigned, in microseconds, not Unix time. Zero is not a valid submission timestamp. No software clock correction is applied. If TSF is unavailable at submission, skip submission and count that generated packet as not submitted.
- `sta_tag` is experiment metadata; 0 identifies untagged traffic, 1–255 identify tagged traffic. Tag uniqueness is the responsibility of experiment configuration, not the protocol. Registry identity remains source IPv4.
- Padding bytes must all be zero. Datagram length must equal `17 + length` and respect the configured size and UDP/IPv4 limit.

No application-level ACK or retransmission.

### TEST_DONE (0x09)

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `generated` | u64 | 8 | Number of generated test packets |
| 10 | `submitted` | u64 | 8 | Number of successful local UDP submissions |

Total size: 18 B. Require `submitted <= generated`. Successful submission does not imply network delivery. Counters are final and immutable during retransmission. Both counters must be zero if generation never started.

## 4. STA state machine

| Protocol state | Internal client state (`CLIENT_` prefix omitted) |
|---|---|
| IDLE | IDLE |
| REGISTERING | WAIT_REG_ACK |
| READY | READY |
| ARMED | ARMED |
| RUNNING | RUNNING |
| FINISHED | WAIT_GENERATOR_DONE, WAIT_TEST_DONE_ACK |

State names are local and are not transmitted.

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> WAIT_REG_ACK: Network and TSF ready / REG_REQ
    WAIT_REG_ACK --> READY: ACK(REG_REQ)
    READY --> ARMED: START_TEST accepted / ACK
    ARMED --> RUNNING: Start reached within test window
    ARMED --> WAIT_GENERATOR_DONE: Test window already elapsed
    RUNNING --> WAIT_GENERATOR_DONE: End reached / finalize generator
    WAIT_GENERATOR_DONE --> WAIT_TEST_DONE_ACK: Final counters / TEST_DONE
    WAIT_TEST_DONE_ACK --> READY: ACK(TEST_DONE)
    note right of IDLE
        REINIT restarts from any active state
    end note
```

A first `START_TEST` is accepted only in `READY`, before any test has been accepted in this lifecycle. Validate configuration, network/TSF readiness, representable deadline arithmetic and resource availability. Record the local monotonic reception time once, when the adapter receives the complete UDP datagram, not when deferred handling or generator preparation later finishes. Accept after generator preparation, both timer arms and a final check that the start deadline has not passed. Commit before sending ACK.

An identical accepted configuration (all four START_TEST fields equal, not a native-structure byte comparison) is acknowledged again in any subsequent active state without moving deadlines, restarting generation, or repeating preparation. A conflicting configuration is ignored until reinitialization. Returning to READY after `ACK(TEST_DONE)` does not permit a second test in the same lifecycle.

## 5. Server state machine

| State | Behavior / transition |
|---|---|
| WAITING_FOR_ALL_STA | Register and acknowledge expected STAs; broadcast START_TEST once all are registered |
| ARMED | Track START_TEST ACKs and wait for nominal start |
| RUNNING | Drain UDP data and accept final reports until RX cutoff |
| FINISHED | Stop reception and report experiment summary |

```mermaid
stateDiagram-v2
    [*] --> WAITING_FOR_ALL_STA: Broadcast REINIT
    WAITING_FOR_ALL_STA --> ARMED: All registered / broadcast START_TEST once
    ARMED --> RUNNING: Nominal start reached
    RUNNING --> FINISHED: RX cutoff reached
    FINISHED --> [*]
```

Track registration, confirmed configuration acceptance and completion per STA, independently from global state. Accept matching START_TEST ACKs and valid TEST_DONE messages after broadcasting the command, even if they arrive outside the nominal scheduling phase but before RX cutoff. Missing configuration ACKs do not block the nominal timer or trigger retransmission. A server-local failure to submit the broadcast aborts the experiment; report the failure and restart manually. Do not send further START_TEST commands in the same lifecycle.

The server acknowledges previously accepted reliable control messages again without repeating their effects. If a STA has not received its registration ACK when the one-shot START_TEST arrives, it ignores that command; a later registration ACK does not authorize recovering the missed start. Report the incomplete run and restart if required. A valid final report or data from a registered STA may arrive even if its START_TEST ACK was lost; handle it normally and keep acceptance confirmation distinct from observed activity. Unregistered senders are ignored. Use an isolated test network with only the intended participants enabled.

## 6. Normal message sequence

```mermaid
sequenceDiagram
    participant S as Linux measurement server
    participant A as ESP32-C6 STA(s)
    participant M as AP monitor / PCAPNG
    Note over M: Capture active before registration
    S->>A: REINIT (broadcast)
    Note over A: Wait for Wi-Fi and valid TSF
    A->>S: REG_REQ (unicast)
    S->>A: ACK(REG_REQ)
    Note over S: All expected STAs registered
    S->>A: START_TEST (broadcast once, delay 2000 ms)
    A->>S: ACK(START_TEST)
    Note over A: Wait until local monotonic start deadline
    loop Test window
        A->>S: TEST_DATA (tx_tsf_us)
        Note over M: Record same uplink frame and Radiotap TSFT
    end
    A->>S: TEST_DONE
    S->>A: ACK(TEST_DONE)
    Note over S: RX cutoff / summary
    Note over M: Stop capture after grace period
```

## 7. Control exchange and duplicate handling

Stop-and-Wait applies only to `REG_REQ` and `TEST_DONE`. The sender retains at most one outstanding reliable message per peer per sending direction, with unchanged encoded bytes.

- Submit initially; retry after 2000 ms until matching ACK, reset or shutdown. No retry limit while exchange remains active.
- Match ACK by source endpoint, `acked_type` and outstanding exchange. Unexpected ACKs are ignored. ACK itself is not acknowledged.
- A local UDP submission failure does not invalidate a pending reliable message or accepted command. An accepted duplicate receives another ACK without repeating the action.
- Retry deadlines are monotonic. Early notifications rearm the original deadline. At or after expiry, make one retry attempt and schedule the next deadline 2000 ms from the current time. No catch-up burst.
- Invalid or unexpected new messages are ignored without ACK.
- `START_TEST` provides an ACK for acceptance but uses one broadcast, not Stop-and-Wait. Identical duplicate commands are idempotent on a STA. `REINIT` and `TEST_DATA` are neither acknowledged nor retried.

## 8. Timing and final reporting

| Operation | Clock |
|---|---|
| STA start/end deadlines | Local monotonic clock |
| STA control retry | Local monotonic clock |
| TX timestamp | STA TSF, microseconds |
| RX timestamp | AP Radiotap TSFT, microseconds |
| Server nominal start and RX cutoff | Server monotonic clock |

The STA derives local deadlines from the instant at which the adapter receives the first accepted START_TEST datagram (sample as early as possible, before deferred preparation):

```text
start_deadline_ns = rx_monotonic_ns + start_delay_ms * 1000000
end_deadline_ns   = start_deadline_ns + duration_s * 1000000000
```

The server samples its monotonic clock immediately before the successful broadcast submission, using that time as the nominal reference:

```text
nominal_start_ns = broadcast_monotonic_ns + start_delay_ms * 1000000
nominal_end_ns   = nominal_start_ns + duration_s * 1000000000
rx_cutoff_ns     = nominal_end_ns + rx_grace_period_ns
```

The server schedule is an approximation: broadcast queueing, per-STA receive processing and local clock drift create start skew. Relative broadcast scheduling does not guarantee an identical physical start instant. It avoids dependence on a shared absolute software clock. Ensure the grace period exceeds expected control delivery/skew and data tail delays.

All arithmetic must be checked for representability; widen operands before multiplication. The STA test window is half-open `[start_deadline_ns, end_deadline_ns)`. Early timer notifications rearm the original deadline. Late starts within the window use remaining time. If either test timer is handled in ARMED at or after end, skip generation and finalize with zero counters. The generator independently enforces the end deadline. TSF reads or updates do not alter the committed monotonic deadlines.

At test end STA requests finalization and sends TEST_DONE only after the generator is quiescent and final counters are available. Finalization must work if generation never started or has already stopped. The server acknowledges accepted reports immediately and continues draining UDP until RX cutoff. Missing reports are recorded as missing; receipt of all final reports is not required for completion.

Drain valid TEST_DATA from registered participating STAs after broadcast and before cutoff, including data arriving before the nominal start or when a START_TEST ACK was lost, to avoid rejecting packets due to the nominal clock approximation. No per-packet latency measurement is performed by the server.

## 9. Reinitialization and local failures

On startup the server sends REINIT once to the broadcast address of the configured interface, from port 8080 to port 5050. No ACK or automatic retransmission is required.

A STA receiving valid REINIT serializes local reset: stop the generator, cancel timers, discard pending exchanges and old queued events, clear accepted configuration and counters. Resume from IDLE only after old services are quiescent. Retain the configured server endpoint and callback bindings; Wi-Fi may be reused. Ensure TSF is valid before registering again. No final report is required for an abandoned test.

Suspend dispatch during reset. Unsupported configurations are ignored. Critical local service failures, partial preparation failures and invalid final counters abort the local lifecycle (CLIENT_FATAL where applicable). Stop dispatch, clean up and permit manual restart. No wire error message, automatic rollback or recovery is specified. A failed ACK submission alone is not critical.

## 10. Validation

The codec rejects unsupported versions, reserved message IDs, incorrect datagram lengths, invalid fields (including zero start delay, zero TX TSF and invalid final counters), and nonzero TEST_DATA padding. The adapter discards socket-truncated datagrams before decoding. The STA checks configured server IPv4 and source port 8080 for all control messages, including broadcasts. The server expects source port 5050 and identifies STAs by source IPv4. All u8 tag values are valid. Version 1 and 2 datagrams are rejected.

Direction, sender, FSM state, clock validity, platform resource limits, known test size and deadline arithmetic are endpoint checks, not just wire decoding.

Both agents must run the shared codec conformance cases in [protocol_test_vectors.md](protocol_test_vectors.md), including the exact START_TEST byte vector, invalid lengths and zero/out-of-range fields. Test endpoint scheduling and duplicate behavior using a deterministic monotonic test clock. Code-level and hardware validation remain required; specification examples alone are not integration test results.

## 11. Measurement records

PCAPNG recorded on the AP monitor interface is the primary per-packet measurement source. Use `TEST_DATA.tx_tsf_us` and Radiotap TSFT (`radiotap.mactime`) to calculate signed TSF-based latency offline. See [Measurement and capture](measurement.md) for timestamp boundaries, packet matching and capture sanity checks.

The server retains only lifecycle status, acceptance confirmations, final generated/submitted counters, diagnostic logs and any required aggregate delivery counters. No per-packet logger, measurement queue, kernel RX ancillary timestamp or CSV output is required. If counting reception losses, distinguish unique server UDP delivery from monitor-observed MAC reception. Missing final reports must remain distinguishable from zero counts.

## 12. Limitations

The initial REINIT and START_TEST broadcasts are not guaranteed to reach every STA. A missing START_TEST ACK does not distinguish a lost broadcast from a lost ACK; incomplete runs may need manual restart. There is no atomic start barrier, reliable start retry, remote early termination, session/control sequence ID, heartbeat, automatic reconnection or automatic recovery. Stale wire datagrams from previous experiments are not distinguishable in all cases. Relative broadcast scheduling provides approximate, not guaranteed simultaneous, starts. Clock-domain and capture validity are prerequisites to TSF latency calculation.
