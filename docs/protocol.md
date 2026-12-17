# Measurement Protocol v2.1

Status: Draft — v2.1 specification.

This revision extends v2.0 with the `PTP_SYNC` message for server-controlled resynchronization during a test. Existing message layouts are unchanged. Implementation conformance and integration testing must be verified separately.

## 1. Transport and parameters

| Parameter | Value |
|---|---|
| Transport | UDP/IPv4 |
| Protocol version | 2 (v2.1 specification) |
| Server UDP port | 8080 |
| STA UDP port | 5050 |
| Framing | One message per UDP datagram |
| Application sockets | One per endpoint |
| STA identification | Source IPv4 address |
| Byte order | Big-endian |
| Integer representation | `uN`: unsigned; `iN`: signed two's complement |
| Control retry interval | 2000 ms |
| Start lead time | 5 s (provisional server default) |
| RX grace period | 2 s (provisional server default) |
| PTP_SYNC dispatch interval | Server-configurable; 0 disables dispatch (e.g. 50 ms when enabled) |

Control messages use unicast, except `REINIT`, which may be broadcast. PTP uses an independent transport. One server run and one STA initialization correspond to one experiment. A new experiment requires `REINIT` or fresh initialization. The wire version remains 2; v2.0 message formats are preserved. No feature negotiation is defined. Resynchronization requires v2.1 support on both endpoints. Version 1 is not supported.

## 2. Common header and message types

All offsets are relative to the beginning of the UDP payload. No implicit alignment or padding is inserted between fields.

| Offset (B) | Field | Type | Size (B) | Value |
|---:|---|---|---:|---|
| 0 | `version` | u8 | 1 | 2 |
| 1 | `msg_type` | u8 | 1 | Message ID |

Common header size: 2 B.

| ID | Message | Direction | Total size (B) | ACK required |
|---|---|---|---:|---|
| 0x01 | `REG_REQ` | STA → Server | 2 | Yes |
| 0x02 | `ACK` | Bidirectional | 3 | No |
| 0x03 | `PTP_SYNC` | Server → STA | 2 | No |
| 0x04 | `PTP_SYNC_DONE` | STA → Server | 2 | Yes |
| 0x06 | `START_TEST` | Server → STA | 16 | Yes |
| 0x08 | `TEST_DATA` | STA → Server | 17 + L | No |
| 0x09 | `TEST_DONE` | STA → Server | 18 | Yes |
| 0x0C | `REINIT` | Server → STA | 2 | No |

L is the number of padding bytes in `TEST_DATA`. All unlisted IDs, including 0x0A, are reserved.

![Protocol v2.1 message layouts](protocol_message_layouts.png)

## 3. Message formats

### REG_REQ (0x01), PTP_SYNC (0x03), PTP_SYNC_DONE (0x04), REINIT (0x0C)

Common header only (2 B). No additional fields.

`REG_REQ` registers a STA. `PTP_SYNC` requests one PTP resynchronization attempt from a running STA. `PTP_SYNC_DONE` reports that its initial synchronized clock is available. `REINIT` restarts the STA lifecycle.

`PTP_SYNC` is unicast, carries no PTP timestamps, and requires neither ACK nor retransmission. Processing is defined in §8.1.

### ACK (0x02)

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 2 | `acked_type` | u8 | 1 |

Total size: 3 B. The permitted values of `acked_type` are 0x01, 0x04, 0x06 and 0x09. ACK confirms acceptance of the indicated control message.

### START_TEST (0x06)

| Offset (B) | Field | Type | Size (B) | Definition |
|---:|---|---|---:|---|
| 2 | `start_time_ns` | i64 | 8 | Absolute start time in the server `CLOCK_REALTIME` domain; Unix epoch ns |
| 10 | `duration_s` | u16 | 2 | Test duration, 1–65535 seconds |
| 12 | `packet_rate_hz` | u16 | 2 | Generated packets per second per STA, 1–65535 |
| 14 | `packet_size_bytes` | u16 | 2 | Maximum complete TEST_DATA UDP payload, 17–65507 B |

Total size: 16 B. The platform may impose smaller packet-size or rate limits. Fixed-size tests use the configured payload size for every packet. The server assigns the same absolute start time to all participating STAs.

### TEST_DATA (0x08)

| Offset (B) | Field | Type | Size (B) |
|---:|---|---|---:|
| 0 | `version` | u8 | 1 |
| 1 | `msg_type` | u8 | 1 |
| 2 | `length` | u16 | 2 |
| 4 | `seq_id` | u32 | 4 |
| 8 | `tx_timestamp_ns` | i64 | 8 |
| 16 | `sta_tag` | u8 | 1 |
| 17 | `padding` | byte array | L |

Fixed header size: 17 B. Total size: `17 + length`.

- `length` counts padding bytes only; valid range: 0–65490. For fixed-size tests, `length = packet_size_bytes - 17`.
- `seq_id` begins at zero for each STA/test and increments for every generated packet, including failed local submissions. No wraparound within a test.
- `tx_timestamp_ns` is the PTP-synchronized Unix epoch timestamp, sampled immediately before local UDP submission, in the same time domain as `start_time_ns`.
- `sta_tag` is experiment metadata: 0x00 identifies untagged traffic; 0x01–0xFF identify tagged traffic. The packet generator uses the configured tag for every packet from a STA in the experiment. Tag assignment and uniqueness are the responsibility of the experiment configuration, not the protocol. Tags do not replace IPv4-based station identification; the protocol does not interpret tags, enforce uniqueness or reject any u8 tag value.
- Padding bytes must all be zero. The actual datagram size must equal `17 + length` and must not exceed the configured packet size or the UDP/IPv4 payload limit.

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
| SYNCHRONIZING | WAIT_PTP_READY, WAIT_PTP_ACK |
| READY | READY |
| ARMED | ARMED |
| RUNNING | RUNNING |
| FINISHED | WAIT_GENERATOR_DONE, WAIT_TEST_DONE_ACK |

Protocol states are local and are not transmitted. The following diagram uses the internal state names.

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> WAIT_REG_ACK: Network ready / REG_REQ
    WAIT_REG_ACK --> WAIT_PTP_READY: ACK(REG_REQ) / start PTP
    WAIT_PTP_READY --> WAIT_PTP_ACK: PTP ready / PTP_SYNC_DONE
    WAIT_PTP_ACK --> READY: ACK(PTP_SYNC_DONE)
    READY --> ARMED: START_TEST accepted / ACK
    ARMED --> RUNNING: Start reached within test window
    ARMED --> WAIT_GENERATOR_DONE: Test window already elapsed
    RUNNING --> RUNNING: PTP_SYNC / request resync
    RUNNING --> WAIT_GENERATOR_DONE: End reached / finalize generator
    WAIT_GENERATOR_DONE --> WAIT_TEST_DONE_ACK: Final counters / TEST_DONE
    WAIT_TEST_DONE_ACK --> READY: ACK(TEST_DONE)
    note right of IDLE
        REINIT restarts from any active state
    end note
```

A first `START_TEST` is accepted only in `READY` before any test has been accepted in the current lifecycle. The configuration must be valid, the synchronized clock available, deadline arithmetic representable, and the start time in the future. Acceptance occurs after generator preparation, both timer arms and a final check that the start deadline has not passed. The configuration is committed before ACK submission.

An identical accepted configuration is acknowledged again in any subsequent state without restarting the test. A different configuration is ignored until reinitialization. Returning to `READY` after `ACK(TEST_DONE)` does not permit a second test in the same lifecycle.

`PTP_SYNC` is processed only in `RUNNING` within the test window. It does not change the protocol state, restart the generator or initiate another reliable control exchange.

## 5. Server state machine (required behavior)

| State | Behavior / transition |
|---|---|
| WAITING_FOR_ALL_STA | Register expected STAs; advance when all are registered |
| WAITING_FOR_SYNC | Wait for all registered STAs to report PTP readiness |
| CONFIGURING | Send START_TEST; wait for configuration ACK from each STA |
| ARMED | All configuration ACKs received; wait for scheduled start |
| RUNNING | Collect data and final reports until RX cutoff; optionally dispatch PTP_SYNC during the test window |
| FINISHED | Stop reception, drain logging queue and save results |

```mermaid
stateDiagram-v2
    [*] --> WAITING_FOR_ALL_STA: Broadcast REINIT
    WAITING_FOR_ALL_STA --> WAITING_FOR_SYNC: All registered
    WAITING_FOR_SYNC --> CONFIGURING: All synchronized
    CONFIGURING --> ARMED: All START_TEST ACKs received
    ARMED --> RUNNING: Scheduled start reached
    RUNNING --> RUNNING: PTP_SYNC dispatch (optional)
    RUNNING --> FINISHED: RX cutoff reached
    FINISHED --> [*]
```

Track registration, synchronization, configuration acceptance and completion per STA, independently of global state. Accept `PTP_SYNC_DONE` from a registered STA while other STAs are registering. Acknowledge previously accepted reliable messages again without repeating their effects while the server is active.

## 6. Normal message sequence

```mermaid
sequenceDiagram
    participant S as Server
    participant C as STA
    S->>C: REINIT (broadcast)
    C->>S: REG_REQ
    S->>C: ACK(REG_REQ)
    Note over C: Independent PTP synchronization
    C->>S: PTP_SYNC_DONE
    S->>C: ACK(PTP_SYNC_DONE)
    Note over S: All STAs synchronized
    S->>C: START_TEST
    C->>S: ACK(START_TEST)
    Note over C,S: Scheduled start
    loop Test window
        C->>S: TEST_DATA
        opt PTP_SYNC dispatch enabled and STA selected
            S->>C: PTP_SYNC
            Note over C: Independent PTP resync attempt, no ACK
        end
    end
    C->>S: TEST_DONE
    S->>C: ACK(TEST_DONE)
    Note over C: READY - test already accepted
    Note over S: RX cutoff / save results
```

## 7. Reliable control exchange

Stop-and-Wait applies only to `REG_REQ`, `PTP_SYNC_DONE`, `START_TEST` and `TEST_DONE`. The sender retains at most one outstanding reliable message per peer per sending direction, with unchanged encoded bytes.

- Submit the initial message immediately; retry after 2000 ms until its matching ACK, reset or endpoint shutdown. There is no retry limit while the exchange is active.
- Match ACK by source endpoint, `acked_type` and outstanding exchange. Unexpected ACKs are ignored. ACK itself is not acknowledged.
- A local UDP submission failure does not invalidate a pending message or an accepted command. A duplicate accepted message receives another ACK without repeating the original action.
- STA uses monotonic retry deadlines. Early timer notifications rearm the original deadline. At or after the deadline, make one retry attempt and schedule the next deadline 2000 ms from the current monotonic time. No catch-up burst.
- Invalid or unexpected new messages are ignored without ACK. `PTP_SYNC`, `TEST_DATA` and `REINIT` are not reliable messages.

## 8. Timing and final reporting

| Operation | Clock |
|---|---|
| Scheduled start | PTP-synchronized clock, converted to local monotonic deadline |
| Start/end timers and retry | Monotonic |
| TX timestamp | PTP-synchronized Unix epoch ns |
| RX timestamp | Server `SO_TIMESTAMPNS` kernel timestamp |
| PTP_SYNC dispatch | Server monotonic clock |
| RX grace period | Monotonic |

STA computes its local deadlines using closely sampled synchronized and monotonic clock readings:

```text
start_deadline = monotonic_now + (start_time_ns - synchronized_now)
end_deadline   = start_deadline + duration_s * 1000000000
```

All deadline arithmetic must be representable. The test window is half-open: `[start_deadline, end_deadline)`. Early timer notifications are rearmed at their original deadlines. A late start within the window uses the remaining time. If either test timer is handled in `ARMED` at or after the end deadline, skip generation and finalize with zero counters. The generator independently enforces the original end deadline. Optional in-test PTP synchronization is triggered by `PTP_SYNC`; clock updates do not modify the committed monotonic deadlines.

The STA requests finalization at test end and sends `TEST_DONE` only after the generator is quiescent and final counters are available. The finalization interface must also work if the generator has already stopped or never started.

Server cutoff corresponds to `start_time_ns + duration_s * 1000000000 + rx_grace_period_ns`, scheduled using the server's monotonic clock. The server acknowledges accepted `TEST_DONE` messages without waiting for the cutoff and continues collecting test data during the grace period. Receipt of every final report is not a prerequisite for saving results. Missing reports are recorded as missing, not as zero counters.

Accept data from participating, configured STAs within the scheduled receive window, even if a configuration ACK was lost. If configuration does not complete normally, there is no automatic coordination or recovery policy; the experiment may need to be restarted manually.

### 8.1. In-test PTP synchronization

- When enabled, the server sends `PTP_SYNC` to configured, non-finished STAs in round-robin order, one unicast datagram per dispatch interval. The interval is a server-local parameter; for N active STAs, the nominal per-STA period is N times the dispatch interval.
- Dispatch begins within the scheduled test window and stops at its end, before the RX grace period. Advance to the next STA regardless of UDP submission success. Do not retry or send catch-up bursts.
- An eligible STA in `RUNNING` requests one nonblocking PTP resynchronization attempt using the latest valid, sufficiently recent `Sync` / `Follow_Up` timestamp pair and initiates `Delay_Req` on the separate PTP transport. If no suitable pair is available or an exchange is already pending, ignore the trigger.
- No application-level response is generated, including no `ACK` or `PTP_SYNC_DONE`. A lost trigger or unsuccessful refresh does not block the experiment; the STA retains its last valid clock model and awaits the next trigger. Test packet generation continues independently.
- Resynchronization may update the clock model used for subsequent TX timestamps. Updates must be safe for concurrent readers; the original test deadlines and packet counters remain unchanged. The PTP timestamp-pair freshness limit, clock estimator, filtering, and TSF-based drift compensation are implementation parameters, not wire fields.
- Round-robin controls trigger dispatch, not completion of PTP exchanges. PTP master Sync cadence is configured independently. No completion or synchronization-accuracy guarantee is defined.

## 9. Reinitialization and local failures

On startup the server broadcasts `REINIT` from port 8080 to port 5050. No ACK or automatic retransmission is required.

A STA receiving valid `REINIT` during normal dispatch performs a serialized local reset: stop generator/PTP, cancel timers, discard pending exchanges and old queued events, and clear the accepted configuration and counters. Resume from `IDLE` only after old services are quiescent. Retain the configured server endpoint and callback bindings; Wi-Fi resources may be reused. No final report is required for an abandoned test.

The firmware suspends dispatch during reset and manages buffered datagrams and service cleanup. No asynchronous reset state, reset token, epoch or reset handshake is defined.

Unsupported configurations are ignored. Critical local service failures, partial preparation failures and invalid final counters abort the local lifecycle (`CLIENT_FATAL` in the portable client). The firmware stops dispatch, cleans up and permits manual restart. No wire error message, automatic rollback or recovery is specified. A failed ACK submission alone is not a critical failure.

## 10. Validation

The wire decoder rejects unsupported versions, reserved message IDs, incorrect datagram lengths, invalid field values and nonzero TEST_DATA padding. The adapter discards socket-truncated datagrams before decoding. The STA accepts decoded control messages only from the configured server IPv4 address and source port 8080, including broadcast REINIT. The server expects STA source port 5050 and identifies STAs by source IPv4 address. All `sta_tag` values are valid; version 1 datagrams are rejected.

Wire decoding does not verify message direction, source, FSM state, clock validity or platform resource limits; these are checked at the relevant endpoint.

## 11. Measurement records

| Field | Source |
|---|---|
| STA identity (`src_ipv4`) | Registered station source IPv4 address, in host byte order |
| STA tag (`sta_tag`) | `TEST_DATA.sta_tag` |
| Sequence ID | `TEST_DATA.seq_id` |
| TX timestamp | `TEST_DATA.tx_timestamp_ns` |
| RX timestamp | Kernel ancillary data (`SO_TIMESTAMPNS`) |
| Packet size | Actual UDP payload length |
| Generated | `TEST_DONE.generated` |
| Submitted | `TEST_DONE.submitted` |

For each accepted `TEST_DATA`, the Protocol Server passes the following record to the Controller through the existing `submit_measurement()` callback:

```c
typedef struct {
    uint32_t src_ipv4;
    uint8_t sta_tag;
    uint32_t seq_id;
    int64_t tx_timestamp_ns;
    int64_t rx_timestamp_ns;
    uint16_t packet_size_bytes;
} server_measurement_t;
```

The station registry and measurement records do not contain a separate internal STA ID. Registry lookup and association of final reports with measurements use IPv4 addresses (`server_sta_t.endpoint.ipv4`). The Controller owns the allocated registry storage; the Protocol Server manages its contents. Callback signatures and registry lifetime requirements are unchanged. The Controller must copy each measurement before the callback returns if it is retained or queued. Raw padding is not forwarded. Final counters are delivered separately through the existing `experiment_finished()` callback; missing reports remain distinguishable from zero counters. The Logger may assign display names or group records by tag, but packet counts and station identity remain keyed by IPv4.

Compute signed one-way software-timestamp latency:

```text
latency_ns = rx_timestamp_ns - tx_timestamp_ns
```

The timestamp interval includes local network-stack and driver processing; it is not pure radio airtime. Count unique received sequence IDs per STA. For a complete valid report, with `received` denoting unique packets received during the window:

```text
local_submission_failures = generated - submitted
post_submission_losses   = submitted - received
total_missing_packets    = generated - received
```

Only compute these loss counts when `received <= submitted <= generated` and the measurements belong to the same experiment. Mark inconsistent or incomplete records rather than assuming zero losses. Post-submission losses may occur anywhere after local UDP acceptance, not only in the radio channel.

## 12. Limitations

No remote early termination with final reporting, guaranteed REINIT or PTP_SYNC delivery, configuration deadline, atomic start guarantee, session/control sequence IDs, heartbeat, state reports, synchronization-loss handling, automatic reconnection or automatic recovery. Stale wire datagrams from previous runs are not distinguishable in all cases. Failed experiments are restarted manually. Clock stability and sufficient scheduling accuracy are assumed. PTP accuracy, queue handling, actual generator implementation and firmware resource management are outside the wire protocol.
