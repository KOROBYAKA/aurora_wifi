#!/usr/bin/env python3
"""Compute latency statistics per station and overall.

Input CSV columns: sta_name,latency_ns,rx_test_time_ns,seq_id

Usage:
    python stats.py data.csv                 # print table to stdout
    python stats.py data.csv -o stats.csv    # also write the table as CSV
    python stats.py data.csv --unit us       # report in microseconds (default: ms)
"""
import argparse
import os
import re
import sys

import pandas as pd

COLUMNS = ["sta_name", "latency_ns", "rx_test_time_ns", "seq_id"]
NS_PER_UNIT = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}
METRICS = ["count", "best", "avg", "median", "p95", "p99", "worst", "stdev"]


def natural_key(name):
    """Sort sta_2 before sta_10."""
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", name)]


def load(path):
    if not os.path.isfile(path):
        raise SystemExit(f"{path}: file not found")
    df = pd.read_csv(path, skipinitialspace=True, dtype={"sta_name": str})
    missing = [c for c in COLUMNS if c not in df.columns]
    if missing:
        raise SystemExit(f"{path}: missing column(s): {', '.join(missing)}")
    if df.empty:
        raise SystemExit(f"{path}: no data rows")
    return df


def summarize(latency_ns, unit):
    scale = NS_PER_UNIT[unit]
    s = latency_ns / scale
    return {
        "count": int(len(s)),
        "best": s.min(),
        "avg": s.mean(),
        "median": s.median(),
        "p95": s.quantile(0.95),
        "p99": s.quantile(0.99),
        "worst": s.max(),
        "stdev": s.std(ddof=0),
    }


def build_table(df, unit):
    rows = {}
    for name in sorted(df["sta_name"].unique(), key=natural_key):
        rows[name] = summarize(df.loc[df["sta_name"] == name, "latency_ns"], unit)
    rows["ALL"] = summarize(df["latency_ns"], unit)
    return pd.DataFrame(rows, index=METRICS).T


def format_table(table, unit):
    value_cols = [c for c in table.columns if c != "count"]
    out = table.copy()
    out["count"] = out["count"].astype(int)
    for c in value_cols:
        out[c] = out[c].map(lambda v: f"{v:.3f}")
    header = f"Latency statistics ({unit}, except count)\n"
    return header + out.to_string()


def main():
    p = argparse.ArgumentParser(description="Per-station and overall latency statistics.")
    p.add_argument("csv", help="input CSV file")
    p.add_argument("-o", "--output", help="also write the table to this CSV file")
    p.add_argument("--unit", choices=NS_PER_UNIT, default="ms",
                   help="unit for the reported values (default: ms)")
    args = p.parse_args()

    table = build_table(load(args.csv), args.unit)
    print(format_table(table, args.unit))

    if args.output:
        out = table.copy()
        out["count"] = out["count"].astype(int)
        out.to_csv(args.output, index_label="sta_name", float_format="%.6f")
        print(f"\nSaved {args.output}", file=sys.stderr)


if __name__ == "__main__":
    main()
