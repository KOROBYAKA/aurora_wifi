# ESP32-C6 measurement client

Set the Wi-Fi credentials in `sta_cfg` and the Measurement Server's IPv4 address in `net_config.server_ip` in `main/config.c`. Set `net_config.sta_tag` if the station should be tagged (default `0`). After IPv4 is ready, the adapter binds UDP port `5050` to receive unicast and broadcast from the configured server on port `8080`. It registers through the portable client FSM, then starts the separate PTP task on request. PTP joins `224.0.1.129` on UDP ports `319` and `320` and uses domain `0`, UDP/IPv4, E2E, and two-step synchronization.

## Build and try on hardware

Activate an ESP-IDF environment, then from `firmware/`:

```sh
idf.py set-target esp32c6   # only if the project is not already configured for ESP32-C6
idf.py build
idf.py -p PORT flash monitor
```

Configure the STA and master on the same multicast-capable IPv4 segment. On the master, for a recent LinuxPTP release (substitute the actual interface for `IFACE`):

```sh
sudo ptp4l -i IFACE -4 -E -S -m --serverOnly=1 --twoStepFlag=1 --domainNumber=0
```

Look for `Clock synchronized` after five valid exchanges. Set the default log verbosity to Debug in `idf.py menuconfig` to see per-exchange timestamps, rejected responses and timeouts. The client pins the first master that completes a valid exchange; it does not implement BMCA or automatic failover to a different master. Stop and restart PTP to select a new master.

## Clock API

`ptp_is_synchronized()` and `ptp_now_ns()` are safe for concurrent task readers. The virtual clock uses `esp_timer_get_time()` plus the estimated master-minus-local offset; path delay is not added separately and the ESP32 system clock is not changed. The initial mapping uses the sample with the lowest corrected delay. `ptp_resync()` requests one asynchronous exchange using a fresh Sync/Follow_Up pair; failed refreshes leave the mapping unchanged. `ptp_stop()` waits until PTP sockets are closed and invalidates the mapping.

TX and RX timestamps are sampled before `sendto()` and after `recvmsg()`, respectively. The readings are expressed in nanoseconds but the local timer has microsecond resolution. Wi-Fi asymmetry, software scheduling, and clock drift can affect accuracy. The client follows the master's time domain; for comparison with the Linux measurement server's `CLOCK_REALTIME`, use a master on that same time scale.

## TEST_DATA generator

The generator borrows the protocol task's measurement socket and tag. It runs only when the portable FSM accepts and schedules a test. The adapter dispatches `CLIENT_EVENT_GENERATOR_DONE` on the protocol task; only the FSM sends `TEST_DONE`.

On `REINIT`, the adapter cancels the protocol timers, resets the generator, and stops PTP before reopening the measurement socket. This drops buffered datagrams and local completions without disconnecting Wi-Fi. The portable client then starts registration again. There is no independent experiment restart on Wi-Fi loss or address change. Restart the experiment if the station's IP changes.

Protocol timers wake the task; the task checks current absolute deadlines before dispatch. It checks socket RX, IPv4 readiness, and PTP readiness at least once per idle FreeRTOS tick, subject to scheduling. During continuous traffic it handles only a bounded batch of datagrams before rechecking timers.

The generator supports 17–1,472-byte UDP payloads (no IP fragmentation on a 1,500-byte MTU) and rates up to 2,000 Hz as an input limit, not a throughput guarantee. It uses absolute one-shot ESP timers rather than FreeRTOS tick delays, skips missed slots without bursts, and stops submitting at the original monotonic end deadline. PTP influences only TX timestamps; a slot is skipped if the synchronized clock is unavailable. Each generated packet gets one local submission attempt, without retries or waiting for radio delivery. The BSD socket call can still spend time in lwIP/driver scheduling; it is not a hard real-time bound.

## Host tests

From `firmware/`:

```sh
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain \
    main/ptp_codec.c tests/test_ptp_codec.c -o /tmp/aurora-ptp-codec
/tmp/aurora-ptp-codec
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain \
    main/ptp_codec.c main/ptp_exchange.c tests/test_ptp_exchange.c -o /tmp/aurora-ptp-exchange
/tmp/aurora-ptp-exchange
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain -I../protocol \
    main/test_data_run.c ../protocol/protocol.c tests/test_test_data_run.c -o /tmp/aurora-test-data-run
/tmp/aurora-test-data-run
```
