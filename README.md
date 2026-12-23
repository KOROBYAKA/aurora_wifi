# AURORA documentation — TSF migration

This directory defines the target TSF-based measurement system. `protocol.md` is the authoritative wire contract shared by all agents. The implementation and CLI must be checked against this specification after the firmware and server changes have been integrated.

- [Protocol specification](protocol.md) — wire layouts, state machines, start timing, validation and reporting.
- [Conformance tests and byte vectors](protocol_test_vectors.md) — normative encoded examples, rejection cases and shared scheduling tests.
- [Message layout diagram](protocol_message_layouts.png) — complete version 3 wire layout.
- [Measurement and capture](measurement.md) — monitor interface, PCAPNG acquisition and offline latency methodology.
- [Client migration task](client_tsf_task.md) — portable client and firmware responsibilities.
- [Server migration task](server_tsf_task.md) — portable server and Linux controller responsibilities.

The two former PTP implementation task documents are superseded by the TSF migration tasks. Preserve their original versions in Git history, not in the active docs directory.

## Integration order

1. A single protocol owner updates shared message IDs, structures, encoder, decoder and codec tests to match `protocol.md`.
2. The server and firmware agents consume that shared API; neither defines an independent wire layout.
3. Run shared codec cases and endpoint-specific host tests before integrating and performing a hardware capture.

## Experiment flow

1. Enable the AP monitor interface and start external PCAPNG capture.
2. Run the measurement server with the L3 interface selected explicitly. It broadcasts REINIT.
3. STAs wait for Wi-Fi and valid TSF, then register. Registration ACK leads directly to READY.
4. Once all expected STAs are registered, the server broadcasts START_TEST once. Each STA begins after the configured local relative delay (default 2000 ms).
5. STAs transmit test packets containing TSF in microseconds and report final counters through TEST_DONE. The monitor records the AP's RX TSFT.
6. Stop capture after the server's receive grace period. Decode and calculate latency offline. No per-packet server logger or separate time-synchronization daemon is needed.

See the protocol for the limitations of relative broadcast start and the measurement guide for clock-domain verification.

## Proposed server CLI

The firmware/server agents should use these names or update documentation to match the final CLI. The example uses the existing build layout and CLI arguments found in the prior README, with an explicit interface argument and without logger/synchronization options.

```bash
make -C measurement_server

./measurement_server/build/measurement_server \
  -i br0 -n 10 -d 60 -f 100 -s 128
```

Use the interface owning the AP subnet IPv4 address (e.g. br0 if bridged, otherwise the relevant WLAN interface). The broadcast address is derived from that interface's IPv4 configuration. Optional `--start-delay-ms` defaults to 2000. Capture is launched separately; see [measurement.md](measurement.md).
