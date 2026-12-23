# Protocol v3 — conformance tests and byte vectors

These vectors are normative examples of the wire contract in [protocol.md](protocol.md). They are test inputs and expected results, not evidence that the implementation already passes. Both the shared codec and endpoint implementations must agree with the contract.

All hexadecimal sequences below represent complete UDP application payloads, excluding UDP/IP/MAC headers. Spaces are for readability. All multibyte integers are big-endian. The wire version is 3; old version 2 frames are invalid even where a message layout has not changed.

## 1. Canonical encoding vectors

| Message | Values | Expected bytes | Length |
|---|---|---|---:|
| REG_REQ (0x01) | None | `03 01` | 2 B |
| ACK(REG_REQ) | acked_type = 0x01 | `03 02 01` | 3 B |
| START_TEST (0x06) | delay = 2000 ms, duration = 60 s, rate = 100 Hz, size = 128 B | `03 06 00 00 07 D0 00 3C 00 64 00 80` | 12 B |
| ACK(START_TEST) | acked_type = 0x06 | `03 02 06` | 3 B |
| TEST_DATA (0x08) | length = 1, seq = 42, tx_tsf_us = 0x0102030405060708, tag = 7, padding = 00 | `03 08 00 01 00 00 00 2A 01 02 03 04 05 06 07 08 07 00` | 18 B |
| TEST_DONE (0x09) | generated = 6000, submitted = 5998 | `03 09 00 00 00 00 00 00 17 70 00 00 00 00 00 00 17 6E` | 18 B |
| ACK(TEST_DONE) | acked_type = 0x09 | `03 02 09` | 3 B |
| REINIT (0x0C) | None | `03 0C` | 2 B |

The illustrative TEST_DATA timestamp is chosen to test all 8 timestamp bytes; it is not a recorded hardware TSF.

For each vector, test exact encoded length, byte-for-byte match, successful decoding into the expected fields, and re-encoding equality. Do not use the size of an in-memory structure as the message length.

## 2. Codec rejection and boundary cases

The codec must reject:

- Version 1 or 2, unsupported message IDs (including 0x03 and 0x04), and messages shorter than the common header.
- ACK of any message other than REG_REQ, START_TEST, or TEST_DONE.
- START_TEST shorter or longer than 12 bytes, including the former 16-byte layout.
- START_TEST with delay = 0, duration = 0, packet rate = 0, or packet size outside 17–65507 B.
- TEST_DATA with zero TSF, nonzero padding, inconsistent length, or datagram larger than the maximum IPv4 UDP payload.
- TEST_DONE with submitted greater than generated.
- Incorrect message lengths for REG_REQ, REINIT, ACK, and TEST_DONE.

Check codec acceptance at representable wire boundaries, including delay 1 and UINT32_MAX, duration/rate 1 and UINT16_MAX, packet size 17 and 65507. The endpoint must subsequently reject configurations outside its platform or timer resource limits. Do not confuse wire validity with a supported firmware configuration.

TEST_DATA with zero padding bytes is valid only when length is zero, the fixed header is 17 B, and TSF is nonzero. Any u8 sta_tag value is valid, including 0 and 255.

## 3. Deterministic START_TEST scheduling

With a monotonic receive time of 10,000,000,000 ns and the canonical START_TEST vector:

- Expected STA start deadline: 12,000,000,000 ns.
- Expected STA end deadline: 72,000,000,000 ns.

An identical duplicate received at 11,000,000,000 ns must produce another ACK after the first command has been committed, but leave both deadlines unchanged. A conflicting command must be ignored without ACK until REINIT.

Generation may begin at 12,000,000,000 ns and must not submit another packet at or beyond 72,000,000,000 ns. Test early timer notifications, a late start before end, and a first start notification at the exact end deadline (zero generated/submitted).

If the first accepted command is received by a different STA at 10,005,000,000 ns, its start and end deadlines are 12,005,000,000 and 72,005,000,000 ns respectively in that clock's local domain. Relative broadcast start does not imply identical physical start times.

On the server, with successful broadcast submission initiated at monotonic time 20,000,000,000 ns, default 2 s start delay and 2 s RX grace period:

- Nominal start = 22,000,000,000 ns.
- Nominal end = 82,000,000,000 ns.
- RX cutoff = 84,000,000,000 ns.

No START_TEST ACK may extend, shorten, or move these server deadlines.

## 4. Client state and generator checks

- Registration occurs only after Wi-Fi and nonzero TSF become available; ACK(REG_REQ) goes directly to READY.
- START_TEST received before registration acknowledgement is ignored; the first valid command in READY commits only after resources and timers are prepared.
- Configuration is rejected if the start deadline passes during preparation or arithmetic cannot be represented. Acceptance ACK is sent only after successful commit.
- Valid identical commands received in ARMED, RUNNING, and after finalization are re-acknowledged without new resource allocation, timer movement, or generation restart.
- TSF is sampled before UDP submission; invalid TSF or failed local submission does not increment submitted. Generated still increments for each generated packet.
- Force early/late timer callbacks, REINIT before and during generation, stale events, lost ACKs, invalid final counters, unexpected senders, and duplicate TEST_DONE acknowledgements.
- No separate PTP state, message, or clock callback is required. TSF reads do not alter monotonic timer deadlines.

## 5. Server state and broadcast checks

- Reject invalid/non-broadcast IPv4 interface configuration; resolve the selected interface's source IPv4 address and broadcast address.
- Startup REINIT and START_TEST use the selected interface, source port 8080, broadcast destination and port 5050. Verify the destination via a captured datagram or a transport mock.
- With N expected STAs, broadcast exactly once on acceptance of the Nth distinct registration, after the last REG_REQ ACK attempt. Duplicate registrations do not increment the registered count or trigger another START_TEST.
- With no START_TEST ACK, a partial set, duplicate ACKs, or all ACKs, maintain the same fixed nominal start and cutoff. No broadcast or unicast START_TEST retry is allowed. Report missing acknowledgements.
- A local START_TEST broadcast submission failure aborts the experiment, without scheduling a successful test.
- Drain TEST_DATA and process TEST_DONE from registered participants even if their START_TEST ACK was lost. Exclude unknown senders and packets outside the server's defined receive window.
- Valid TEST_DONE is acknowledged immediately; repeated identical reports are acknowledged again without changing final counters. Missing final reports remain distinguishable from reports of zero generated/submitted.
- Service monotonic deadlines with a continuously readable socket. Finish at RX cutoff without writing per-packet CSV files.

## 6. Integration and hardware checks

Run the shared protocol codec tests first, then client and server host tests, then build the ESP32-C6 firmware and Linux server. If available, use a matching local client adapter to check the full control exchange and repeat-test behavior.

For hardware acceptance, run a small one-STA test followed by a multi-STA test with the monitor interface active. Verify a single START_TEST broadcast, the encoded delay and other fields, acceptance ACKs, uplink TEST_DATA, unique sequence IDs, final reports, and Radiotap TSFT availability. Check timestamp domain and capture validity using [measurement.md](measurement.md).

Record actual test results, unsupported cases, driver limitations, and configuration used. Do not claim hardware accuracy or successful integration based solely on these expected vectors.
