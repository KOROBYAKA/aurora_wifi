# Linux client adapter

The Linux client adapter runs one AURORA measurement station (STA) in a Linux process. It exercises the v3 measurement protocol without Wi-Fi hardware or firmware. The adapter uses the shared C client state machine in `protocol/` for registration, test scheduling, and completion reporting. The C++ adapter supplies Linux UDP I/O, clocks, timers, and packet generation through a `poll()`-based event loop.

## Build

From the repository root, with GNU Make, C11 and C++17 compilers, and the CLI11 headers (`CLI/CLI.hpp`) installed:

```sh
make -C linux_client_adapter
```

The executable is `linux_client_adapter/build/linux_client_adapter`. To run the Python 3 loopback peer tests (UDP ports `5050` and `8080` must be free):

```sh
make -C linux_client_adapter test
```

To remove the build outputs:

```sh
make -C linux_client_adapter clean
```

## Command line

```text
linux_client_adapter/build/linux_client_adapter --server-ip IPv4 [--bind-ip IPv4] [--tag 0-255]
```

| Option | Meaning |
| --- | --- |
| `--server-ip` | Required. Unicast dotted-decimal IPv4 address of the measurement server. The server uses UDP port `8080`. |
| `--bind-ip` | Optional. Defaults to `0.0.0.0`, leaving Linux to choose the outgoing interface and source IP by routing. A specific address selects a local interface as described below. |
| `--tag` | Optional. STA tag carried in test data. Integer from `0` to `255`, default `0`. It does not change the UDP port or station identity; the server distinguishes STAs by source IPv4 address. |

Each process uses one UDP socket bound to `0.0.0.0:5050` for control and test traffic. Supplying a specific `--bind-ip` selects the device that owns that address with `SO_BINDTODEVICE`; the socket still binds the wildcard address so it can receive the server's limited broadcast. The supplied address must be the only configured IPv4 address on that interface. Linux commonly allows the initial device binding on a fresh socket without elevated privileges, but kernel or security policy may restrict it. Running multiple adapter instances on port `5050` in the same network namespace is not supported. Use one namespace and one distinct source IP per STA; keep port `5050` on all of them.

## Single- and two-STA examples

All processes share the **same Linux kernel and time namespace**. The server and an isolated Ethernet bridge live in the `aurora-ap` network namespace; each STA has its own network namespace and a veth link to the bridge. The setup requires `iproute2` and permission to create network namespaces and virtual interfaces (the examples use `sudo`). Run the commands from the repository root.

Build both binaries:

```sh
make -C linux_client_adapter
make -C measurement_server
```

Create the network in a setup terminal. Use `stations='1'` for a single STA or change it to `stations='1 2'` for two STAs.

```sh
stations='1'
sudo ip netns add aurora-ap
sudo ip -n aurora-ap link set lo up
sudo ip -n aurora-ap link add br0 type bridge
sudo ip -n aurora-ap addr add 192.0.2.1/24 dev br0
sudo ip -n aurora-ap link set br0 up
sudo ip -n aurora-ap route add default dev br0 src 192.0.2.1

for sta in $stations; do
    sudo ip netns add "aurora-sta${sta}"
    sudo ip -n "aurora-sta${sta}" link set lo up
    sudo ip -n aurora-ap link add "ap-sta${sta}" type veth peer name "peer${sta}"
    sudo ip -n aurora-ap link set "peer${sta}" netns "aurora-sta${sta}"
    sudo ip -n aurora-ap link set "ap-sta${sta}" master br0
    sudo ip -n aurora-ap link set "ap-sta${sta}" up
    sudo ip -n "aurora-sta${sta}" addr add "192.0.2.1${sta}/24" dev "peer${sta}"
    sudo ip -n "aurora-sta${sta}" link set "peer${sta}" up
done
```

The default route exists only in `aurora-ap`. It gives the server's existing `sendto()` to `255.255.255.255:5050` an outgoing device and the source address `192.0.2.1`. The STAs reach the server through their directly connected subnet. No links or routes are added to the host's default namespace.

**Start the clients first** in separate terminals so they are listening when the server sends its initial `REINIT` broadcast. They retry registration while the server is absent. Start STA 1 for either run; omitting `--bind-ip` here demonstrates the default source selection:

```sh
sudo ip netns exec aurora-sta1 linux_client_adapter/build/linux_client_adapter \
    --server-ip 192.0.2.1
```

For a two-STA run, also start STA 2, this time with explicit device selection and a non-default tag:

```sh
sudo ip netns exec aurora-sta2 linux_client_adapter/build/linux_client_adapter \
    --server-ip 192.0.2.1 --bind-ip 192.0.2.12 --tag 2
```

Once the clients are running, start the measurement server in another terminal with `--simulate-tsf`. Match `-n` to the number of clients. These examples request a two-second test at 20 packets per second per STA, with 256-byte UDP payloads.

```sh
# Single STA:
sudo ip netns exec aurora-ap measurement_server/build/measurement_server \
    --simulate-tsf -n 1 -d 2 -f 20 -s 256

# Two STAs (run instead of the single-STA command):
sudo ip netns exec aurora-ap measurement_server/build/measurement_server \
    --simulate-tsf -n 2 -d 2 -f 20 -s 256
```

Check the server console for measurement counts. Start fresh client processes before each server run. After the run, stop any remaining processes with Ctrl-C before deleting the namespaces. In the setup terminal, with `stations` still set as above:

```sh
for sta in $stations; do
    sudo ip netns del "aurora-sta${sta}"
done
sudo ip netns del aurora-ap
```

## Simulated TSF and known limitations

- **No real TSF or capture.** The adapter uses Linux `CLOCK_MONOTONIC` divided by 1,000 (nanoseconds to whole microseconds) as its simulated Wi-Fi TSF. The server must use `--simulate-tsf`, not the real `--tsf-reference PATH` option. Network namespaces leave the clock shared; separate time namespaces or kernels are not supported. This setup does not capture Wi-Fi frames or validate hardware timestamps or radio behavior.
- **Best-effort pacing.** The generator uses the original absolute `CLOCK_MONOTONIC` start and end deadlines; waking up late does not extend the test. It skips missed send slots instead of sending catch-up bursts. The sequence number advances only for a generated packet, including when its UDP send fails; skipped slots do not consume sequence numbers. Linux scheduling and the millisecond rounding of `poll()` timeouts can cause jitter or lower the achieved rate, particularly at high requested rates. There are no hard real-time guarantees.
- **No overall client timeout.** The client normally exits when the server acknowledges `TEST_DONE`; `SIGINT` or `SIGTERM` can also stop it. A missing peer or ACK can leave it waiting indefinitely.
