# AURORA Wi-Fi Measurement System

AURORA is a TUNI research project for measuring one-way UDP packet latency and delivery over Wi-Fi using ESP32-C6 stations (STAs) and a Linux measurement server. Software PTP synchronizes station clocks with the Linux host. The server records kernel RX timestamps and calculates latency as `RX timestamp - TX timestamp`, including network-stack and driver processing.

## Project structure

| Module | Description |
| --- | --- |
| [`firmware/`](firmware/) | ESP32-C6 Wi-Fi client, PTP synchronization, packet generator and protocol adapter. |
| [`protocol/`](protocol/) | Platform-independent C message codec and client/server state machines. |
| [`measurement_server/`](measurement_server/) | Linux experiment controller, UDP receiver and CSV logger. |
| [`linux_client_adapter/`](linux_client_adapter/) | Linux test client with simulated PTP for protocol validation. |
| [`docs/`](docs/) | [Protocol specification (v2.1)](docs/protocol.md) and message layouts. |

## Experiment flow

```mermaid
sequenceDiagram
    participant S as Measurement Server
    participant C as ESP32-C6 STA(s)
    participant P as PTP Master
    Note over S,C: Registration
    S->>C: REINIT (broadcast)
    C->>S: REG_REQ
    S->>C: ACK
    Note over S,C: Initial synchronization
    loop Initial PTP exchanges
        P->>C: Sync / Follow_Up
        C->>P: Delay_Req
        P->>C: Delay_Resp
    end
    C->>S: PTP_SYNC_DONE
    S->>C: ACK
    Note over S,C: Test configuration (all STAs ready)
    S->>C: START_TEST (start time, duration, rate, size)
    C->>S: ACK
    Note over S,C: Scheduled start and measurement
    loop Test duration
        C->>S: TEST_DATA (sequence ID, TX timestamp, payload)
        opt Periodic resynchronization enabled
            S->>C: PTP_SYNC
            Note over C,P: Best-effort PTP refresh
        end
    end
    Note over S,C: Completion
    C->>S: TEST_DONE (generated, submitted)
    S->>C: ACK
    Note over S: RX grace period and CSV output
```

## Build and flash firmware

Activate an ESP-IDF environment supporting ESP32-C6. In `firmware/main/config.c`, set the Wi-Fi credentials in `sta_cfg`, the server IPv4 address in `net_config.server_ip`, and optionally `net_config.sta_tag`.

From the repository root:

```bash
cd firmware
idf.py set-target esp32c6
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

Replace `/dev/ttyACM0` with the board's serial port. See the [firmware README](firmware/README.md) for additional configuration and host tests.

## Build and run the measurement server

On Ubuntu/Debian, install the build dependencies and LinuxPTP:

```bash
sudo apt install build-essential libcli11-dev linuxptp
make -C measurement_server
```

Start the PTP master on the Linux AP in a separate terminal. Replace `IFACE` with the Wi-Fi network interface connected to the STAs:

```bash
sudo ptp4l -i IFACE -4 -E -S -m --serverOnly=1 --twoStepFlag=1 --domainNumber=0
```

The PTP master and measurement server must use the same time scale. The network must support PTP multicast and UDP broadcast.

After the STAs have connected to Wi-Fi, launch the measurement server from the repository root:

```bash
./measurement_server/build/measurement_server \
    -n 10 -d 60 -f 100 -s 128 -o results/test.csv \
    --ptp-sync-interval-ms 500
```

| Argument | Description |
| --- | --- |
| `-n`, `--sta_num` | Number of STAs. |
| `-d`, `--duration` | Test duration in seconds. |
| `-f`, `--packet_rate` | Packets per second per STA (firmware limit: 2000 Hz). |
| `-s`, `--payload_size` | UDP payload size (firmware range: 17–1472 bytes). |
| `-o`, `--output` | Output CSV path. |
| `--ptp-sync-interval-ms` | Optional PTP refresh request interval in ms (default: 0, disabled). |

The measurement protocol uses UDP ports 8080 (server) and 5050 (STA). PTP uses UDP ports 319/320 and multicast address `224.0.1.129`.

Results are written to CSV after the test. Start a new server instance to run another experiment; its `REINIT` broadcast resets registered stations without requiring a reboot, provided they receive it. Keep the PTP master running between tests.
