#!/usr/bin/env python3
"""Plot per-station latency over time.

Input CSV columns: sta_name,latency_ns,rx_test_time_ns,seq_id

Usage:
    python plot_latency.py data.csv                 # interactive window
    python plot_latency.py data.csv -o latency.png  # save to file (png/svg/pdf)
    python plot_latency.py data.csv --line          # connect the dots with lines
    python plot_latency.py data.csv --x-unit s      # time axis in seconds
"""
import argparse
import re

import matplotlib.pyplot as plt
import pandas as pd

COLUMNS = ["sta_name", "latency_ns", "rx_test_time_ns", "seq_id"]
NS_PER_UNIT = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}
COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600",
          "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]
MARKERS = ["o", "s", "^", "D", "v", "P", "X"]


def natural_key(name):
    """Sort sta_2 before sta_10."""
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", name)]


def load(path):
    df = pd.read_csv(path, skipinitialspace=True, dtype={"sta_name": str})
    missing = [c for c in COLUMNS if c not in df.columns]
    if missing:
        raise SystemExit(f"{path}: missing column(s): {', '.join(missing)}")
    if df.empty:
        raise SystemExit(f"{path}: no data rows")
    return df


def plot(df, x_unit="ns", title="Latency per station", line=False):
    fig, ax = plt.subplots(figsize=(11, 5.5), layout="constrained")

    for i, name in enumerate(sorted(df["sta_name"].unique(), key=natural_key)):
        sta = df[df["sta_name"] == name].sort_values("rx_test_time_ns")
        n = len(sta)
        if line:
            style = dict(
                linestyle="-",
                linewidth=2 if n <= 1000 else 1,
                marker=MARKERS[i % len(MARKERS)],
                # Drop the markers on long captures, where they would merge
                markersize=7 if n <= 100 else 0,
                markeredgecolor="white",
            )
        else:
            style = dict(
                linestyle="none",
                # Round dots; the shape changes only once the colors repeat
                marker=MARKERS[i // len(COLORS) % len(MARKERS)],
                # Smaller dots on long captures, so they overlap less
                markersize=7 if n <= 100 else 4 if n <= 1000 else 2,
                markeredgecolor="white" if n <= 100 else "none",
            )
        ax.plot(
            sta["rx_test_time_ns"] / NS_PER_UNIT[x_unit],
            sta["latency_ns"] / 1e6,  # ns -> ms
            label=name,
            color=COLORS[i % len(COLORS)],
            **style,
        )

    ax.set_title(title, loc="left")
    ax.set_xlabel(f"rx_test_time ({x_unit})")
    ax.set_ylabel("Latency (ms)")
    ax.set_ylim(bottom=0)
    ax.grid(color="#e6e6e6", linewidth=0.8)
    ax.set_axisbelow(True)
    ax.spines[["top", "right"]].set_visible(False)
    ax.legend(loc="upper left", bbox_to_anchor=(1, 1), frameon=False,
              markerscale=1 if line else 7 / ax.lines[0].get_markersize())
    return fig


def main():
    p = argparse.ArgumentParser(description="Plot per-station latency over time.")
    p.add_argument("csv", help="input CSV file")
    p.add_argument("-o", "--output", help="save to this file instead of opening a window")
    p.add_argument("--line", action="store_true",
                   help="connect each station's points with a line (default: dots only)")
    p.add_argument("--x-unit", choices=NS_PER_UNIT, default="ns",
                   help="unit of the time axis (default: ns)")
    p.add_argument("--title", default="Latency per station")
    args = p.parse_args()

    fig = plot(load(args.csv), args.x_unit, args.title, args.line)
    if args.output:
        fig.savefig(args.output, dpi=150)
        print(f"Saved {args.output}")
    else:
        plt.show()


if __name__ == "__main__":
    main()