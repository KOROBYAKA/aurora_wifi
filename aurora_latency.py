#!/usr/bin/env python3
"""
Aurora WiFi — TSF-based one-way latency analyzer.

Parses pcapng captured on a monitor-mode VIF, extracts UDP test-data packets
sent from ESP32 STAs to the Linux AP, and computes per-packet one-way delay
as (radiotap.mactime − payload.tsf_tx_us). Both timestamps live in the AP's
WiFi TSF domain — no software clock sync required.

Usage:
    python3 aurora_latency.py capture.pcapng
    python3 aurora_latency.py capture.pcapng --save-csv out.csv
    python3 aurora_latency.py capture.pcapng --save-png out.png
    python3 aurora_latency.py capture.pcapng --save-csv out.csv --save-png out.png
"""
import argparse
import csv
import sys
from collections import defaultdict

# =========================================================================
# CONFIGURATION — edit as needed
# =========================================================================

# Only count packets whose IP destination matches this (the AP's IP)
DST_FILTER = "192.168.4.1"

# Traffic type — currently only UDP datagrams are supported
TRAFFIC_TYPE = "UDP"

# Destination UDP port used by the measurement protocol server
UDP_DST_PORT = 8080

# Protocol V3 payload layout (see /protocol/protocol.h)
#   [0:2]  type/subtype (0x03 0x08 = TEST_DATA)
#   [2:4]  length (BE u16)
#   [4:8]  seq number (BE u32)
#   [8:16] tsf_tx µs (BE u64) — ESP TSF at TX moment
#   [16]   sta_tag
#   [17:]  padding
PAYLOAD_SEQ_OFFSET = 4
PAYLOAD_TSF_OFFSET = 8
PAYLOAD_TAG_OFFSET = 16
PAYLOAD_MIN_LEN = 17

# radiotap.mactime wrap mask. On many drivers the mactime is only a 32-bit
# TSF counter (wraps every ~71 min). If both sides fit within one wrap window
# the simple masked subtraction gives the correct delta.
TSF_MASK = 0xFFFFFFFF

# Delays above this are treated as "invalid" (either TSF wrap, sync hiccup
# right after beacon, or packet reorder). Keep at None to keep all points.
SANITY_MAX_DELAY_US = 1_000_000  # 1 second

# =========================================================================

try:
    from scapy.all import rdpcap, RadioTap, Dot11, IP, UDP, Raw
except ImportError:
    sys.exit("scapy required:  pip install scapy")

# matplotlib imported lazily so --save-csv works on headless hosts without it
plt = None


def extract_records(pcap_path):
    """Parse pcap and return list of per-packet dicts with delay computed."""
    print(f"Reading {pcap_path} ...", flush=True)
    packets = rdpcap(pcap_path)
    print(f"  {len(packets)} total frames in capture", flush=True)

    records = []
    t0 = None
    skipped_no_ip = 0
    skipped_wrong_dst = 0
    skipped_wrong_port = 0
    skipped_short = 0
    skipped_no_mactime = 0

    for p in packets:
        if IP not in p or UDP not in p:
            skipped_no_ip += 1
            continue
        if p[IP].dst != DST_FILTER:
            skipped_wrong_dst += 1
            continue
        if p[UDP].dport != UDP_DST_PORT:
            skipped_wrong_port += 1
            continue
        if Raw not in p:
            skipped_short += 1
            continue
        raw = bytes(p[Raw])
        if len(raw) < PAYLOAD_MIN_LEN:
            skipped_short += 1
            continue
        if RadioTap not in p:
            skipped_no_mactime += 1
            continue
        rt = p[RadioTap]
        mactime = (getattr(rt, 'mac_timestamp', None)
                   or getattr(rt, 'TSFT', None))
        if mactime is None:
            skipped_no_mactime += 1
            continue

        seq = int.from_bytes(raw[PAYLOAD_SEQ_OFFSET:PAYLOAD_SEQ_OFFSET + 4],
                             'big')
        tsf_tx = int.from_bytes(raw[PAYLOAD_TSF_OFFSET:PAYLOAD_TSF_OFFSET + 8],
                                'big')
        tag = raw[PAYLOAD_TAG_OFFSET]

        delay_us = (mactime - tsf_tx) & TSF_MASK

        t = float(p.time)
        if t0 is None:
            t0 = t

        records.append({
            'pcap_time': t,
            'rel_time_s': t - t0,
            'src_ip': p[IP].src,
            'src_mac': p[Dot11].addr2 if Dot11 in p else None,
            'sta_tag': tag,
            'seq': seq,
            'tsf_tx_us': tsf_tx,
            'mactime_rx_us': mactime,
            'delay_us': delay_us,
        })

    print(f"  filter dst={DST_FILTER}  port={UDP_DST_PORT}")
    print(f"  kept:            {len(records)}")
    print(f"  skipped (not IP/UDP):   {skipped_no_ip}")
    print(f"  skipped (wrong dst):    {skipped_wrong_dst}")
    print(f"  skipped (wrong port):   {skipped_wrong_port}")
    print(f"  skipped (short/no raw): {skipped_short}")
    print(f"  skipped (no mactime):   {skipped_no_mactime}")
    return records


def summarize(records):
    import statistics
    by_sta = defaultdict(list)
    for r in records:
        key = (r['sta_tag'], r['src_ip'])
        by_sta[key].append(r['delay_us'])

    print()
    print(f"{'=' * 90}")
    print(f"Per-STA latency summary (all values in µs)")
    print(f"{'=' * 90}")
    print(f"{'tag':>5}  {'src_ip':>15}  {'n':>6}  "
          f"{'min':>7}  {'median':>8}  {'mean':>8}  "
          f"{'stdev':>8}  {'p95':>8}  {'p99':>8}  {'outliers':>9}")
    for (tag, ip), delays in sorted(by_sta.items()):
        if len(delays) < 2:
            continue
        # count obvious outliers
        outliers = sum(1 for d in delays
                       if SANITY_MAX_DELAY_US is not None
                       and d > SANITY_MAX_DELAY_US)
        clean = ([d for d in delays if d <= SANITY_MAX_DELAY_US]
                 if SANITY_MAX_DELAY_US is not None else list(delays))
        if len(clean) < 2:
            continue
        s = sorted(clean)
        n = len(s)
        print(f"0x{tag:02x}  {ip:>15}  {n:>6}  "
              f"{s[0]:>7}  {s[n // 2]:>8}  {int(statistics.mean(s)):>8}  "
              f"{int(statistics.stdev(s)):>8}  "
              f"{s[n * 95 // 100]:>8}  {s[n * 99 // 100]:>8}  "
              f"{outliers:>9}")
    print()


def save_csv(records, path):
    fields = ['pcap_time', 'rel_time_s', 'src_ip', 'src_mac',
              'sta_tag', 'seq', 'tsf_tx_us', 'mactime_rx_us', 'delay_us']
    with open(path, 'w', newline='') as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in records:
            w.writerow(r)
    print(f"CSV saved: {path} ({len(records)} rows)")


def plot(records, png_path=None):
    global plt
    if plt is None:
        try:
            import matplotlib
            if png_path:
                matplotlib.use('Agg')  # headless
            import matplotlib.pyplot as _plt
            plt = _plt
        except ImportError:
            sys.exit("matplotlib required:  pip install matplotlib")

    by_sta = defaultdict(lambda: {'t': [], 'd': []})
    for r in records:
        # drop sanity outliers from the plot
        if (SANITY_MAX_DELAY_US is not None
                and r['delay_us'] > SANITY_MAX_DELAY_US):
            continue
        key = f"STA tag=0x{r['sta_tag']:02x}  ({r['src_ip']})"
        by_sta[key]['t'].append(r['rel_time_s'])
        by_sta[key]['d'].append(r['delay_us'] / 1000.0)  # µs → ms

    fig, ax = plt.subplots(figsize=(14, 7))
    colors = plt.cm.tab10.colors
    for i, (name, data) in enumerate(sorted(by_sta.items())):
        ax.scatter(data['t'], data['d'],
                   label=f"{name}  n={len(data['d'])}",
                   s=10, alpha=0.6,
                   color=colors[i % len(colors)],
                   edgecolors='none')
    ax.set_xlabel('Capture time (s, relative to first packet)')
    ax.set_ylabel('One-way latency (ms)   [mactime_rx − tsf_tx]')
    ax.set_title('Aurora WiFi — TSF-based one-way latency per packet')
    ax.grid(True, alpha=0.3)
    ax.legend(loc='best', fontsize=9, framealpha=0.9)
    plt.tight_layout()
    if png_path:
        plt.savefig(png_path, dpi=120)
        print(f"PNG saved: {png_path}")
    else:
        plt.show()


def main():
    ap = argparse.ArgumentParser(
        description='TSF-based latency analyzer for Aurora WiFi pcapng captures')
    ap.add_argument('pcap', help='pcapng file from mon0 capture')
    ap.add_argument('--save-csv', metavar='FILE',
                    help='save per-packet records as CSV')
    ap.add_argument('--save-png', metavar='FILE',
                    help='save scatter plot as PNG (headless; '
                         'interactive window if omitted)')
    args = ap.parse_args()

    records = extract_records(args.pcap)
    if not records:
        sys.exit('No matching records — check DST_FILTER / UDP_DST_PORT.')

    summarize(records)

    if args.save_csv:
        save_csv(records, args.save_csv)
    if args.save_png:
        plot(records, args.save_png)
    elif not args.save_csv:
        # neither flag → show interactive plot
        plot(records, None)


if __name__ == '__main__':
    main()