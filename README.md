# AURORA Wi-Fi Measurement System

AURORA is a TUNI research project for measuring UDP packet delivery and one-way latency over Wi-Fi. [Measurement Protocol v3](docs/protocol.md) uses IEEE 802.11 TSF in microseconds for the shared experiment start and each station's TX timestamp. The Linux server runs the experiment and counts received packets. Packet capture, Radiotap timestamp extraction and latency analysis happen in separate tools, not in the server.

| Module | Description |
|---|---|
| [`protocol/`](protocol/) | Platform-independent C codec and client/server state machines |
| [`measurement_server/`](measurement_server/) | Linux experiment controller and UDP receiver |
| [`linux_client_adapter/`](linux_client_adapter/) | Same-host Linux test client with simulated TSF |
| [`firmware/`](firmware/) | ESP32-C6 station firmware; the hardware test requires a firmware revision compatible with protocol v3 |

The server broadcasts `REINIT` at startup. A station registers only after IPv4 and usable BSS TSF are available. When all required stations are registered, the server sends the same absolute TSF start to each one. The server counts `TEST_DATA` through RX grace and prints station totals and any `TEST_DONE` reports at cutoff. Restart the server to begin another experiment; its `REINIT` starts a new station lifecycle.

## Build and run

On Ubuntu/Debian, install `build-essential` and `libcli11-dev`, then run:

```sh
make -C protocol test
make -C measurement_server
make -C linux_client_adapter
```

For an AP experiment, run the external AP TSF reference producer and start monitor capture separately. Once the v3 stations have joined the BSS, start the server:

```sh
measurement_server/build/measurement_server -n 2 -d 10 -f 100 -s 256 \
    --tsf-reference /run/aurora/tsf-reference
```

The [server README](measurement_server/README.md) defines the reference-file format. Verify that the AP's Radiotap timestamps are in the same TSF domain before comparing them to the stations' payload timestamps. The server does not write CSV. For an experiment without Wi-Fi hardware, use the [Linux adapter](linux_client_adapter/README.md) and the server's `--simulate-tsf` mode. That mode is not suitable for ESP32 or remote-host measurements.
