#!/usr/bin/env python3
"""Compares two nntp_bench result files (from run.py) and prints a Markdown table.

Exit status 1 when throughput drops or CPU per GB rises by more than the threshold.
Compare results from the same machine only; run.py records the machine in each file.
"""

import argparse
import json
import sys


def load(path):
    with open(path) as handle:
        return json.load(handle)


def index(result):
    return {(row["depth"], row["rtt_ms"]): row for row in result["summary"]}


def change(base, current):
    return (current - base) / base if base else 0.0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("baseline")
    parser.add_argument("current")
    parser.add_argument("--threshold", type=float, default=0.10)
    args = parser.parse_args()

    base = load(args.baseline)
    current = load(args.current)
    for key in ("system", "machine", "cpu_model"):
        if base["machine"].get(key) != current["machine"].get(key):
            print(f"warning: machine differs in {key}: {base['machine'].get(key)!r} vs {current['machine'].get(key)!r}", file=sys.stderr)
    if base["params"] != current["params"]:
        print("warning: params differ, results may not be comparable", file=sys.stderr)

    base_rows = index(base)
    current_rows = index(current)
    print(f"baseline: {base['commit']}{' (dirty)' if base['dirty'] else ''} {base['timestamp']}")
    print(f"current:  {current['commit']}{' (dirty)' if current['dirty'] else ''} {current['timestamp']}")
    print()
    print("| depth | RTT ms | base MB/s | cur MB/s | Δ MB/s | base CPU s/GB | cur CPU s/GB | Δ CPU | base p99 ms | cur p99 ms | Δ p99 | verdict |")
    print("|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")

    regressions = 0
    for key in sorted(base_rows.keys() & current_rows.keys()):
        b = base_rows[key]
        c = current_rows[key]
        b_mbs = b["throughput_mb_s"]["median"]
        c_mbs = c["throughput_mb_s"]["median"]
        b_cpu = b["cpu_s_per_gb_median"]
        c_cpu = c["cpu_s_per_gb_median"]
        d_mbs = change(b_mbs, c_mbs)
        d_cpu = change(b_cpu, c_cpu)
        d_p99 = change(b["p99_ms_median"], c["p99_ms_median"])
        regressed = d_mbs < -args.threshold or d_cpu > args.threshold
        regressions += regressed
        verdict = "REGRESSION" if regressed else "ok"
        print(f"| {key[0]} | {key[1]} | {b_mbs:.1f} | {c_mbs:.1f} | {d_mbs:+.1%} | {b_cpu:.3f} | {c_cpu:.3f} | {d_cpu:+.1%} | "
              f"{b['p99_ms_median']:.2f} | {c['p99_ms_median']:.2f} | {d_p99:+.1%} | {verdict} |")

    missing = base_rows.keys() ^ current_rows.keys()
    if missing:
        print(f"\nnot compared (present in one file only): {sorted(missing)}")
    print(f"\nthreshold {args.threshold:.0%}; regressions: {regressions}")
    return 1 if regressions else 0


if __name__ == "__main__":
    sys.exit(main())
