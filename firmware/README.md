# ESP32-C6 PTP client

The firmware starts the Wi-Fi STA from `main/config.c`, then starts a FreeRTOS task that waits for IPv4 and joins `224.0.1.129` on UDP ports `319` and `320`. It implements the default PTP domain (`0`), UDP/IPv4, E2E and two-step synchronization. PTP runs independently of the AURORA measurement protocol.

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

## Host tests

From `firmware/`:

```sh
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain \
    main/ptp_codec.c tests/test_ptp_codec.c -o /tmp/aurora-ptp-codec
/tmp/aurora-ptp-codec
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -Imain \
    main/ptp_codec.c main/ptp_exchange.c tests/test_ptp_exchange.c -o /tmp/aurora-ptp-exchange
/tmp/aurora-ptp-exchange
```
