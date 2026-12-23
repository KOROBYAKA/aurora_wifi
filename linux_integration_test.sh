#!/usr/bin/env bash
set -euo pipefail

usage() {
    echo "Usage: $0 [sta_count] [duration_s] [rate_hz] [payload_bytes]"
    echo 'Run with sudo. Builds both programs unless SERVER_BIN or CLIENT_BIN is supplied for the corresponding program.'
}

if [[ ${1-} == --help || ${1-} == -h ]]; then
    usage
    exit 0
fi
if (( $# > 4 )); then
    usage >&2
    exit 2
fi

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
SERVER=${SERVER_BIN:-}
CLIENT=${CLIENT_BIN:-}
N=${1-1}
DURATION=${2-10}
RATE=${3-100}
SIZE=${4-128}

for value in "$N" "$DURATION" "$RATE" "$SIZE"; do
    if [[ ! $value =~ ^[1-9][0-9]{0,4}$ ]]; then
        echo 'Expected positive decimal integers without leading zeros.' >&2
        exit 2
    fi
done
if (( N > 10 || DURATION > 65535 || RATE > 65535 || SIZE < 17 || SIZE > 65507 )); then
    echo 'Invalid parameters: STA 1-10, duration/rate 1-65535, payload 17-65507.' >&2
    exit 2
fi
if (( EUID != 0 )); then
    echo 'Run with sudo (network namespaces require privileges).' >&2
    exit 1
fi
for cmd in ip ss timeout awk; do
    if ! command -v "$cmd" >/dev/null; then
        echo "Required command not found: $cmd" >&2
        exit 1
    fi
done
for bin in "$SERVER" "$CLIENT"; do
    if [[ -n $bin && ( ! -f $bin || ! -x $bin ) ]]; then
        echo "Executable not found: $bin" >&2
        exit 1
    fi
done
if [[ -z $SERVER || -z $CLIENT ]] && ! command -v make >/dev/null; then
    echo 'Required command not found: make' >&2
    exit 1
fi

OUT=$(mktemp -d "$ROOT/results-linux-XXXXXXXX")
BUILD_ROOT=
LIMIT=$((DURATION + 45))
# Clients start before the server and each can spend up to 5 seconds binding.
CLIENT_LIMIT=$((LIMIT + 5 * N + 5))
PREFIX="aurora-$$"
SERVER_NS="$PREFIX-server"
SERVER_IP=10.200.0.1
namespaces=()
pids=()

cleanup() {
    local pid i
    for pid in "${pids[@]}"; do kill -TERM "$pid" 2>/dev/null || true; done
    for pid in "${pids[@]}"; do wait "$pid" 2>/dev/null || true; done
    for ((i=${#namespaces[@]}-1; i>=0; i--)); do
        ip netns del "${namespaces[i]}" 2>/dev/null || true
    done
    if [[ -n $BUILD_ROOT ]]; then
        rm -rf -- "$BUILD_ROOT" || true
    fi
    if [[ -n ${SUDO_UID:-} && -n ${SUDO_GID:-} ]]; then
        chown -R -- "$SUDO_UID:$SUDO_GID" "$OUT" || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
printf 'Logs: %s\n' "$OUT"

build() {
    local component=$1 log="$OUT/build-$1.log"
    printf 'Building %s...\n' "$component"
    if ! make -C "$ROOT/$component" BUILD_DIR="$BUILD_ROOT/$component" all >"$log" 2>&1; then
        echo "Build failed for $component; see $log" >&2
        exit 1
    fi
}

if [[ -z $SERVER || -z $CLIENT ]]; then
    BUILD_ROOT=$(mktemp -d /tmp/aurora-linux-build.XXXXXXXX)
fi
if [[ -z $SERVER ]]; then
    build measurement_server
    SERVER="$BUILD_ROOT/measurement_server/measurement_server"
fi
if [[ -z $CLIENT ]]; then
    build linux_client_adapter
    CLIENT="$BUILD_ROOT/linux_client_adapter/linux_client_adapter"
fi

ip netns add "$SERVER_NS"
namespaces+=("$SERVER_NS")
ip -n "$SERVER_NS" link set lo up
ip -n "$SERVER_NS" link add br0 type bridge
ip -n "$SERVER_NS" addr add "$SERVER_IP/24" dev br0
ip -n "$SERVER_NS" link set br0 up
# Route the limited REINIT broadcast inside the isolated server namespace.
ip -n "$SERVER_NS" route add default dev br0 src "$SERVER_IP"

for ((i=1; i<=N; i++)); do
    ns="$PREFIX-sta$i"
    ip netns add "$ns"
    namespaces+=("$ns")
    ip -n "$ns" link set lo up
    ip -n "$SERVER_NS" link add "v$i" type veth peer name eth0 netns "$ns"
    ip -n "$SERVER_NS" link set "v$i" master br0
    ip -n "$SERVER_NS" link set "v$i" up
    ip -n "$ns" addr add "10.200.0.$((i+1))/24" dev eth0
    ip -n "$ns" link set eth0 up
done

# Clients must be listening before the server sends its one-shot REINIT.
for ((i=1; i<=N; i++)); do
    ns="$PREFIX-sta$i"
    tag=0
    if (( i == 1 && N > 1 )); then tag=1; fi
    timeout --kill-after=2s "${CLIENT_LIMIT}s" ip netns exec "$ns" "$CLIENT" \
        --server-ip "$SERVER_IP" --bind-ip 0.0.0.0 --tag "$tag" \
        >"$OUT/sta_$i.log" 2>&1 &
    pids[i]=$!

    ready=0
    for ((attempt=0; attempt<50; attempt++)); do
        if [[ -n $(ip netns exec "$ns" ss -H -lun 'sport = :5050') ]]; then
            ready=1
            break
        fi
        kill -0 "${pids[i]}" 2>/dev/null || break
        sleep 0.1
    done
    if (( ! ready )); then
        echo "STA $i did not bind UDP 5050; see $OUT/sta_$i.log" >&2
        exit 1
    fi
done

# Network namespaces share the same CLOCK_MONOTONIC time base.
timeout --kill-after=2s "${LIMIT}s" ip netns exec "$SERVER_NS" "$SERVER" \
    --simulate-tsf -n "$N" -d "$DURATION" -f "$RATE" -s "$SIZE" \
    >"$OUT/server.log" 2>&1 &
pids[0]=$!

server_status=0
wait "${pids[0]}" || server_status=$?
unset 'pids[0]'
if (( server_status != 0 )); then
    echo "Server failed (exit $server_status); see $OUT/server.log" >&2
    exit "$server_status"
fi

failed=0
for ((i=1; i<=N; i++)); do
    if wait "${pids[i]}"; then
        :
    else
        echo "STA $i failed (exit $?); see $OUT/sta_$i.log" >&2
        failed=1
    fi
    unset 'pids[i]'
done
(( failed == 0 )) || exit 1

# Require measured packets and a nonempty TEST_DONE report from each expected STA.
if ! awk -v expected="$N" -v prefix="${SERVER_IP%.*}." '
    /[[:space:],:]received[[:space:]]*=[[:space:]]*[1-9][0-9]*([[:space:],]|$)/ &&
    /[[:space:],:]submitted[[:space:]]*=[[:space:]]*[1-9][0-9]*([[:space:],]|$)/ {
        sta = $1
        sub(/:$/, "", sta)
        measured[sta] = 1
    }
    END {
        for (i = 1; i <= expected; i++)
            if (!measured[prefix (i+1)]) exit 1
    }
' "$OUT/server.log"; then
    echo "Missing measurements or nonempty TEST_DONE reports from some STAs; see $OUT/server.log" >&2
    exit 1
fi
printf 'Server and %d STA(s) completed; counts: %s/server.log\n' "$N" "$OUT"
