# Protocol API v3 — TSF migration

Status: target API contract for the migration, not a reference generated from the current source headers. The current repository headers must be checked by the implementing agents.

[Protocol specification](protocol.md) is authoritative for messages, validation, timing and FSM behavior. [Conformance tests](protocol_test_vectors.md) define shared test cases. This document defines the responsibilities and semantics of the portable API in `protocol/` and its platform adapters. Keep existing function names and signatures where compatible; the shared protocol owner must coordinate any actual header changes with both endpoint owners. Operation names in the tables below describe capabilities, not necessarily literal C symbols.

## 1. Module boundaries

| Component | Responsibility |
|---|---|
| Shared codec | Encode, decode and validate v3 datagrams; no sockets, timers or platform clocks. |
| Protocol client | Registration, START_TEST acceptance, local deadlines, reliable exchanges, generator lifecycle and reset. |
| Firmware adapter | Wi-Fi/TSF readiness, UDP transport, monotonic clock, timer delivery, generator and platform resource management. |
| Protocol server | Station registry, broadcast initiation, nominal test window, control acknowledgements and aggregate experiment status. |
| Linux controller | Interface selection, broadcast resolution, UDP transport, monotonic timers, diagnostics and final summary. |
| External capture/analysis | PCAPNG acquisition and offline TSF latency calculation; not a protocol callback or server logger. |

The portable client and server must not depend on ESP-IDF, Linux socket types, PTP, tshark or packet capture libraries.

## 2. Shared codec and types

The common header contains a version byte (3) and message ID. The supported IDs and exact encoded lengths are:

| Message | ID | UDP payload size |
|---|---:|---:|
| REG_REQ | 0x01 | 2 B |
| ACK | 0x02 | 3 B |
| START_TEST | 0x06 | 12 B |
| TEST_DATA | 0x08 | 17 B + padding length |
| TEST_DONE | 0x09 | 18 B |
| REINIT | 0x0C | 2 B |

Remove former PTP message types and codec branches; IDs 0x03 and 0x04 remain reserved. Reject older versions. Do not renumber the remaining message types.

### START_TEST configuration

The shared type `protocol_start_test_t`, associated with `PROTOCOL_START_TEST` (0x06), must expose these fields:

| Field | C type | Unit / valid range |
|---|---|---|
| `start_delay_ms` | `uint32_t` | Relative milliseconds, 1–UINT32_MAX |
| `duration_s` | `uint16_t` | Seconds, 1–65535 |
| `packet_rate_hz` | `uint16_t` | Packets/s per STA, 1–65535 |
| `packet_size_bytes` | `uint16_t` | Total TEST_DATA UDP payload, 17–65507 |

The server explicitly supplies 2000 ms by default. There is no implicit default in the decoder. Remove the absolute PTP start timestamp and any synchronized-clock scheduling fields.

Encode the fields in table order, big-endian, immediately after the common header. Encoded size is exactly 12 bytes; do not use `sizeof(protocol_start_test_t)` as the wire size. For delay 2000 ms, duration 60 s, rate 100 Hz and packet size 128 B:

```text
03 06 00 00 07 D0 00 3C 00 64 00 80
```

### TEST_DATA and TEST_DONE

- TEST_DATA exposes a 16-bit padding length, a 32-bit sequence ID, a 64-bit unsigned `tx_tsf_us` and an 8-bit station tag. The fixed encoded header is 17 B; TSF is at offset 8. Padding is zero-filled. Reject a zero TX TSF.
- TEST_DONE exposes unsigned 64-bit `generated` and `submitted` counters. Require `submitted <= generated`. The counters are immutable after finalization.
- ACK identifies the acknowledged message type. Only REG_REQ, START_TEST and TEST_DONE are valid ACK targets.

### Codec operations

| Operation | Contract |
|---|---|
| Encode | Takes a typed message and caller-owned output buffer/capacity; validates fields and reports success and actual encoded length, or failure. |
| Decode | Takes a complete UDP payload and its actual length; validates the common header, type, exact length, range constraints and padding. Returns typed data or failure with no usable decoded message. |
| TEST_DATA assembly | Uses the same wire contract as the generic codec. A prebuilt frame may be updated with the current TSF immediately before UDP submission, but must use the shared offset, width and big-endian encoding and must never submit a zero TSF. |

A socket-truncated datagram must be rejected before decoding. Direction, source endpoint, protocol state, local clock readiness and limits of generator resources are checked by the endpoint rather than by a standalone codec. Do not retain borrowed receive-buffer pointers across asynchronous dispatch; copy the required fields or transfer buffer ownership explicitly. The encoder must not serialize native struct padding.

## 3. Client API

Remove all PTP operations from the existing client API (including `client_ops_t`), its state enum, events, configuration and timer dispatch. There is no SYNCED or SYNCHRONIZING state, no PTP-ready wire message and no start/stop/resynchronize PTP callback.

### Adapter inputs / events

| Input | Meaning |
|---|---|
| Initialization | Bind the configured server endpoint and platform operations/context. |
| Network ready | Wi-Fi and UDP are operational and associated-AP TSF is nonzero. Start registration. |
| RX datagram | Deliver a validated/non-truncated UDP payload or decoded message, source endpoint and local monotonic reception time. |
| Timer notification | Identify the active local timer: reliable retry, test start or test end. |
| Generator completion | Supply final generated/submitted counts only when the generator can no longer submit packets. |
| REINIT | Received through the same RX path; reset local lifecycle, including generator and timers. |

Capture the monotonic reception timestamp immediately when the complete datagram is received, before enqueueing/deferred handling. If reception and dispatch are separate, the RX event must preserve this timestamp. It is local metadata, not part of START_TEST's wire payload.

### Client platform operations

| Operation | Required semantics |
|---|---|
| Monotonic time | Return time in nanoseconds from a non-adjustable local monotonic clock. |
| UDP submit | Send to the configured endpoint; success means the entire datagram was locally submitted, not delivered. |
| Arm/cancel timer | Use a monotonic deadline; early notifications rearm the original deadline. |
| Generator prepare | Accept the decoded configuration and scheduling information; allocate/prepare required resources without sending data. Report success or failure. |
| Generator start | Start prepared generation within the committed test window and enforce the original end deadline. |
| Generator finalize | Stop generation and provide one final completion event, including when generation never started. |
| Reset services | Quiesce the generator and timers and invalidate callbacks from the previous lifecycle before registration restarts. |

Retain the existing callback context mechanism. The firmware adapter, not the portable protocol client, owns the UDP socket, TSF read, ESP timers, FreeRTOS tasks, synchronization primitives and packet buffers. The TSF read is used for readiness and per-packet timestamp generation, not to drive protocol timers. No adjusted-clock getter is needed.

### START_TEST acceptance and scheduling

The client accepts a first valid START_TEST only in READY after ACK(REG_REQ), once per REINIT lifecycle.

```text
start_deadline_ns = rx_monotonic_ns + uint64(start_delay_ms) * 1000000
end_deadline_ns   = start_deadline_ns + uint64(duration_s) * 1000000000
```

Check representability before every addition; check platform/timer limits. Pass the original monotonic end deadline to the generator. Complete preparation, arm both timers and check that the start deadline is still in the future. Commit the accepted configuration/deadlines and ARMED state before attempting ACK(START_TEST). Clean up partial failures according to the specification; do not send an acceptance ACK for a rejected command.

Store the accepted configuration by value. Compare all four fields for duplicate detection. An identical duplicate is re-acknowledged without new preparation, timer arms or deadline changes. Conflicting configurations are ignored. Returning to READY after TEST_DONE ACK does not allow accepting another test before REINIT.

Registration and TEST_DONE retain their matching-ACK retries (2000 ms); neither relies on PTP. If a start notification is handled after the end deadline, do not start generation. Finalize and report zero generated/submitted. If within the window, use only its remaining time. Cancel obsolete timers and reject stale callbacks during reset. All FSM inputs must be serialized.

### Generator submission contract

Construct the packet and determine its sequence ID before submission. Sample the associated-AP TSF in microseconds as close to UDP submission as practical and encode it into the TEST_DATA header using the common codec contract. Reject unavailable/zero TSF or an expired monotonic end deadline; count the generated packet but do not count a successful submission. Increment the submitted counter only on complete local UDP submission. Do not hold a protocol lock across the full generation loop. Final counters must be published only after the worker is quiescent.

## 4. Server API

Remove all PTP state, per-STA synchronization flags, PTP ready events, resynchronization timers and callbacks from the server and controller. The expected number of registered STAs is sufficient to initiate the test.

### Configuration

| Parameter | Meaning |
|---|---|
| Expected STA count | Number of participants required before broadcast. |
| START_TEST configuration | The shared `protocol_start_test_t`; default delay 2000 ms. |
| RX grace period | Monotonic duration in nanoseconds; default 2 s. |
| IPv4 interface/endpoint | Linux controller configuration: selected interface, source IPv4, directed broadcast IPv4, server port 8080 and STA port 5050. |

The selected interface and socket are owned by the Linux adapter. Resolve the broadcast destination once from the selected interface's IPv4 configuration. Do not add a Linux interface-name dependency to the portable server.

### Server platform operations

| Operation | Required semantics |
|---|---|
| Monotonic time | Supply monotonic nanoseconds for nominal scheduling. |
| Unicast send | Send ACK to the validated source endpoint of a registered/accepted STA. |
| Broadcast send | Submit one encoded datagram to the configured directed broadcast destination on UDP port 5050, from selected source IPv4 and port 8080. Return local submission result. |
| Arm/cancel timer | Schedule nominal start and RX cutoff; dispatch timers even under continuous UDP traffic. |
| Experiment finished | Preserve a summary notification such as the existing `experiment_finished()` operation. Allow reporting per-STA registration, START_TEST acceptance confirmation and final counters, distinguishing missing reports from zero counts. |

A dedicated broadcast operation or a destination-aware existing send operation is sufficient; do not require two socket implementations. Enable SO_BROADCAST in the Linux controller and ensure egress through the chosen interface.

Remove `submit_measurement()` and any associated per-packet measurement record, queue or logger API that is no longer used. Remove realtime and kernel RX timestamp plumbing if only needed for PTP/the former logger. Keep lifecycle diagnostics and optional aggregate delivery counters.

### Server inputs / events

| Input | Meaning |
|---|---|
| Startup | Initialize registry and monotonic timer state, submit REINIT broadcast once. |
| RX datagram | Deliver complete payload or decoded message and source endpoint. No kernel RX wall-clock timestamp is required. |
| Timer notification | Process nominal start or RX cutoff; recheck current monotonic time. |
| Shutdown | Cancel timers, finish/abort the run and release adapter resources. |

Use IPv4 station identity (the former `server_sta_t.endpoint.ipv4` registry convention); validate source port 5050. ACK accepted REG_REQ duplicates without increasing the count. The last registration ACK attempt must precede START_TEST.

Sample monotonic time immediately before submitting the single START_TEST broadcast. Calculate and validate nominal deadlines using that sample, then commit the schedule on successful submission.

```text
nominal_start_ns = broadcast_monotonic_ns + uint64(start_delay_ms) * 1000000
nominal_end_ns   = nominal_start_ns + uint64(duration_s) * 1000000000
rx_cutoff_ns     = nominal_end_ns + rx_grace_period_ns
```

All calculations must be representable. Abort on local broadcast failure. A successful local broadcast submission is not confirmation of delivery. START_TEST has no retry timer or automatic retransmission. Track acknowledgements independently of observed data and TEST_DONE. Drain valid data and handle valid final reports from registered STAs after broadcast and before cutoff, even without START_TEST ACK. ACK valid duplicate TEST_DONE without overwriting counters or repeating completion effects. Report the final state at cutoff.

## 5. Migration and compatibility checklist

| Existing API area | Action |
|---|---|
| Shared PTP messages, constants and codec helpers | Remove; reserve old IDs. |
| `protocol_start_test_t` and its encoded-size constant | Replace absolute clock field with `start_delay_ms`; encoded length 12. |
| TEST_DATA timestamp | Replace synchronized nanoseconds with unsigned `tx_tsf_us`; retain wire offset 8. |
| Client and server PTP states, events, clock correction and operation callbacks | Remove. |
| RX adapter / client dispatch | Preserve monotonic receive time for START_TEST. |
| Reliable control API | Retain REG_REQ and TEST_DONE; START_TEST acknowledgement only. |
| Server transport | Support interface-selected directed broadcast; retain unicast ACKs. |
| Generator API | Retain preparation/start/finalization, monotonic deadline and final counters; use TSF only for TX timestamps. |
| Server per-packet measurement callback and logger | Remove; keep aggregate status and final summary. |
| Reset, peer identity, shared codec ownership | Retain. |

One agent must own the shared headers and codec changes. Other agents must consume these shared definitions, not implement their own message structs or serializers. Update both adapters and test mocks in the same migration. The actual public C declarations must match this contract; fill in verified function names, signatures, return codes, timer enums and ownership rules from the resulting headers rather than introducing a parallel API.

Run [shared conformance tests](protocol_test_vectors.md), endpoint FSM tests with fake monotonic clocks, both endpoint builds and hardware integration. Include a delayed-dispatch START_TEST case, duplicate acceptance with unchanged deadlines, lost registration/START_TEST ACK cases, start after expiry, zero TSF, generator finalization, and REINIT with queued callbacks. No code-level compatibility or build result is implied by this document.
