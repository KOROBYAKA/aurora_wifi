# ESP32-C6 measurement client

Set the Wi-Fi credentials in `sta_cfg` and the Measurement Server's IPv4 address in `net_config.server_ip` in `main/config.c`. Set `net_config.sta_tag` if the station should be tagged (default `0`). After IPv4 is ready AND the associated-AP TSF has become nonzero, the adapter binds UDP port `5050` to receive unicast ACKs and the server's broadcast `START_TEST`/`REINIT` on port `8080`, then registers through the portable client FSM. The protocol uses relative start scheduling: `START_TEST` carries a `start_delay_ms` and the adapter derives monotonic start/end deadlines from the local reception time. TSF is used only for per-packet TX timestamps.

## Build and try on hardware

Activate an ESP-IDF environment, then from `firmware/`:

```sh
idf.py set-target esp32c6   # only if the project is not already configured for ESP32-C6
idf.py build
idf.py -p PORT flash monitor
```

No PTP daemon is needed. The station reads TSF through `esp_wifi_get_tsf_time(WIFI_IF_STA, ...)` and writes it as a big-endian `uint64` (microseconds) into the 8-byte `tx_tsf_us` field of each `TEST_DATA` packet, as late as possible before `sendto()`. The AP side reads the matching 64-bit microsecond TSF value at RX time from `radiotap.mactime` (captured via a monitor-mode VIF). Because both sides read the same hardware counter, one-way latency is `AP_receive_tsf_us − ESP_send_tsf_us` with microsecond resolution.

## Clock references

- Protocol scheduling: the portable client runs entirely on the firmware's monotonic clock (`esp_timer_get_time()` in nanoseconds). The adapter captures `rx_monotonic_ns` immediately after `recvmsg()` for every UDP datagram; the FSM uses it to compute `start_deadline_ns = rx_monotonic_ns + start_delay_ms * 1_000_000` and `end_deadline_ns = start_deadline_ns + duration_s * 1_000_000_000`.
- Per-packet TX timestamp: `test_generator.c::submit()` samples `esp_wifi_get_tsf_time(WIFI_IF_STA, ...)` and writes the raw microsecond value (big-endian uint64) into bytes 8..15 of the `TEST_DATA` header immediately before `sendto()`. An unavailable or zero TSF causes the slot to be skipped (counted as generated but not submitted), per protocol v3.

## TEST_DATA generator

The generator borrows the protocol task's measurement socket and tag. It runs only when the portable FSM accepts and schedules a test. The adapter dispatches `CLIENT_EVENT_GENERATOR_DONE` on the protocol task; only the FSM sends `TEST_DONE`.

On `REINIT`, the adapter cancels the protocol timers and resets the generator before reopening the measurement socket. This drops buffered datagrams and local completions without disconnecting Wi-Fi. The portable client then starts registration again. There is no independent experiment restart on Wi-Fi loss or address change. Restart the experiment if the station's IP changes.

Protocol timers wake the task; the task checks current absolute deadlines before dispatch. It checks socket RX and IPv4 readiness at least once per idle FreeRTOS tick, subject to scheduling. During continuous traffic it handles only a bounded batch of datagrams before rechecking timers.

The generator supports 17–1,472-byte UDP payloads (no IP fragmentation on a 1,500-byte MTU) and rates up to 2,000 Hz as an input limit, not a throughput guarantee. It uses absolute one-shot ESP timers rather than FreeRTOS tick delays, skips missed slots without bursts, and stops submitting at the original monotonic end deadline. Each generated packet gets one local submission attempt, without retries or waiting for radio delivery. The BSD socket call can still spend time in lwIP/driver scheduling; it is not a hard real-time bound.

## Host tests

From `firmware/`:

```sh
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain -I../protocol \
    main/test_data_run.c ../protocol/protocol.c tests/test_test_data_run.c -o /tmp/aurora-test-data-run
/tmp/aurora-test-data-run
```
