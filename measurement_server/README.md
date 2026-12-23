# Wi-Fi measurement server (Protocol v3)

Build on Linux with a C++17 compiler and CLI11 headers installed:

```sh
make -C measurement_server
```

The server implements the Protocol v3 wire contract. A single UDP/IPv4 socket is bound to the IPv4 address of the chosen network interface on port 8080. `REINIT` is broadcast once at startup via the directed broadcast address of the chosen interface and UDP port 5050. After the expected number of STAs has been registered, `START_TEST` is delivered to each STA as a **round-robin unicast with retries** on UDP port 5050; each retry rewrites the message's `start_delay_ms` field to the current remaining-time to the absolute start deadline, so every STA targets the same monotonic start moment regardless of when it first receives the message. Retries stop per-STA on ACK, and the whole cycle stops once all STAs have ACKed or the remaining delay falls below the safety margin. Per-packet CSV logging and PTP have been removed; packet-level measurements are collected externally (tshark + Radiotap).

## Usage

```sh
measurement_server/build/measurement_server -i br0 -n 10 -d 60 -f 100 -s 128
```

| Option | Required | Description |
|---|---|---|
| `-i, --interface NAME` | yes | Network interface whose IPv4 address is used as the UDP source and whose directed broadcast address is used for `REINIT` / `START_TEST`. |
| `-n, --sta_num N` | yes | Expected number of STAs. |
| `-d, --duration S` | yes | Test duration in seconds. |
| `-f, --packet_rate HZ` | yes | Packet rate per STA in Hz. |
| `-s, --payload_size B` | yes | Full `TEST_DATA` UDP payload size in bytes (17–65507). |
| `--start-delay-ms MS` | no | Relative start delay encoded into the first `START_TEST` unicast, default 2000 ms. Each retry rewrites this field to the remaining time to the absolute start moment. |

The interface must exist and provide exactly one IPv4 address with a broadcast address; otherwise the server exits before opening the socket. `SO_BINDTODEVICE` is requested to pin outgoing traffic to the chosen interface; if the process lacks `CAP_NET_RAW`, the source-address bind alone remains in effect and a diagnostic is logged.

## Output

Per-STA line: IPv4, `start_ack=yes|NO`, bytes received, `TEST_DONE` totals or `no TEST_DONE report`. A final summary line reports how many STAs sent accepted `START_TEST` acknowledgements and final reports and the aggregate generated/submitted/received counts. All timers (start, cutoff) use `CLOCK_MONOTONIC`.
