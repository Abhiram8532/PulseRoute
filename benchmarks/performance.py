"""Alternate baseline and candidate processes and compare their outputs."""

import argparse
import csv
import os
from pathlib import Path
from statistics import median
import subprocess

WORK = dict(single=1000, burst=200, fragment=1000, adaptive=20000,
            adaptive_v2=20000, wfq=20000, edf=20000, fifo=20000)
FIELDS = ("operations digest elapsed_ns cpu_ns allocations allocated_bytes "
          "peak_rss_kib send_calls receive_calls p50_ns p95_ns p99_ns").split()


def measure(driver, case):
    command = [driver, case, str(WORK[case])]
    line = subprocess.check_output(command, text=True, timeout=40).strip()
    return dict(zip(FIELDS, (int(x) if x else None for x in line.split(",")), strict=True))


def metrics(row):
    n = row["operations"]
    return {
        "operations_per_s": n * 1e9 / row["elapsed_ns"],
        "cpu_ns_per_op": row["cpu_ns"] / n,
        "allocations_per_op": row["allocations"] / n,
        "bytes_per_op": row["allocated_bytes"] / n,
        "peak_rss_kib": row["peak_rss_kib"],
        "send_calls_per_op": row["send_calls"] / n,
        "receive_calls_per_op": row["receive_calls"] / n,
        **{key: row[key] for key in ("p50_ns", "p95_ns", "p99_ns")},
    }


def save(path, rows):
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--cpu", type=int, help="pin both programs to a logical CPU")
    parser.add_argument("--pairs", type=int, default=12)
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("at least one pair is required")
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    raw, summary = [], []
    for case in WORK:
        results = {"before": [], "after": []}
        expected = None
        for pair in range(args.pairs):
            for name in (reversed(results) if pair % 2 else results):
                row = measure(args.directory / name, case)
                identity = (row["operations"], row["digest"])
                if expected is not None and identity != expected:
                    raise RuntimeError(f"{case} output mismatch {identity} vs {expected}")
                expected = identity
                raw.append(dict(case=case, pair=pair + 1, version=name, **row))
                results[name].append(metrics(row))
        for name, runs in results.items():
            values = {k: round(median(r[k] for r in runs), 4) if v is not None else None
                      for k, v in runs[0].items()}
            summary.append(dict(case=case, version=name, **values))
            print(f"{case:12} {name:6} {values['operations_per_s']:10,.0f} ops/s")
    save(args.directory / "performance_runs.csv", raw)
    save(args.directory / "performance_summary.csv", summary)
    print(f"Saved both CSVs in {args.directory}")


if __name__ == "__main__":
    main()
