"""Drive separate PulseRoute echo and load processes over real UDP sockets."""
import argparse
import csv
import ipaddress
import selectors
import statistics
import subprocess
import sys
from contextlib import contextmanager, nullcontext
from pathlib import Path

from lab import network_pair
from run import PROFILES, write

ROOT = Path(__file__).resolve().parents[1]
# Sessions, payload bytes, ticks per second, requests per session per tick.
CASES = {
    "steady": (1, 128, 200, 1),
    "concurrent": (16, 512, 100, 1),
    "fragment": (4, 4096, 20, 1),
    "fanout": (64, 64, 10, 1),
    "overload": (1, 256, 2, 160),
}
# Each profile is applied independently in both directions.
LINKS = {key: phases[0] for key, phases in PROFILES.items() if len(phases) == 1}
LINKS["jitter"] = (10000, 10000, 3000, 10000)


@contextmanager
def server(binary, host, prefix=()):
    proc = subprocess.Popen([*prefix, binary, "serve", host, "0"],
                            stdout=subprocess.PIPE, text=True)
    try:
        with selectors.DefaultSelector() as ready:
            ready.register(proc.stdout, selectors.EVENT_READ)
            if not ready.select(5):
                raise TimeoutError("echo server did not start")
        fields = proc.stdout.readline().split()
        if len(fields) != 2 or fields[0] != "READY":
            raise RuntimeError("echo server failed before READY")
        yield host, int(fields[1])
        if proc.poll() is not None:
            raise RuntimeError("echo server exited during trial")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc.stdout.close()


def check(row):
    if not (row["planned"] == row["offered"] + row["skipped"]
            and row["offered"] == row["accepted"] + row["full"]
            and row["accepted"] == row["echoed"] + row["missing"]
            and 0 <= row["timely"] <= row["echoed"]
            and row["retry_packets"] <= row["data_packets"]):
        raise ValueError(f"Broken request accounting {row}")
    latency = [row[k] for k in ("p50_ms", "p95_ms", "p99_ms")]
    if row["echoed"]:
        if not 0 <= latency[0] <= latency[1] <= latency[2]:
            raise ValueError("Invalid latency percentiles")
    elif any(x is not None for x in latency):
        raise ValueError("Latency without echoes")


def measure(binary, target, workload, duration_ms, deadline_ms, drain_ms, prefix=()):
    command = [*prefix, binary, *map(str, (*target, *workload, duration_ms, deadline_ms, drain_ms))]
    result = subprocess.run(command, check=True, text=True, stdout=subprocess.PIPE,
                            timeout=15 + (duration_ms + drain_ms) / 1000)
    record, = csv.DictReader(result.stdout.splitlines())
    return parse_record(record)


def parse_record(record):
    row = {k: (None if v == "" else float(v) if k.endswith(("_ms", "_mbps")) else int(v))
           for k, v in record.items()}
    check(row)
    return row


def trial(args, case, repeat):
    profile = args.netem
    mode = "netem" if profile else "remote" if args.remote else "loopback"
    workload = CASES[case]
    with network_pair(LINKS.get(profile)) as (names, hosts):
        prefixes = [["ip", "netns", "exec", n] if n else [] for n in names]
        host = "::1" if args.ipv6 else hosts[0]
        endpoint = nullcontext(args.remote) if args.remote else server(
            args.bin_dir / "pulse_node", host, prefixes[0])
        with endpoint as target:
            values = measure(args.bin_dir / "pulse_load", target, workload,
                             args.duration_ms, args.deadline_ms, args.drain_ms, prefixes[1])
            family = ipaddress.ip_address(target[0]).version
    peers, size, hz, burst = workload
    return dict(mode=mode, ip_version=family, profile=profile or "", case=case, run=repeat,
                peers=peers, payload_bytes=size, hz=hz, burst=burst, duration_ms=args.duration_ms,
                deadline_ms=args.deadline_ms, drain_ms=args.drain_ms, **values)


def summarize(rows):
    totals = {k: sum(r[k] for r in rows) for k in
              ("planned", "skipped", "accepted", "full", "echoed", "missing", "timely",
               "data_packets", "retry_packets", "queue_expired")}
    def median(key):
        samples = [r[key] for r in rows if r[key] is not None]
        return round(statistics.median(samples), 6) if samples else None

    config = {key: rows[0][key] for key in (
        "mode", "ip_version", "profile", "case", "peers", "payload_bytes", "hz", "burst",
        "duration_ms", "deadline_ms", "drain_ms")}
    return dict(**config, runs=len(rows), **totals,
                echo_ratio=round(totals["echoed"] / totals["planned"], 6),
                timely_ratio=round(totals["timely"] / totals["planned"], 6),
                min_peer_echoes=min(r["min_peer_echoes"] for r in rows),
                runs_with_echoes=sum(r["echoed"] > 0 for r in rows),
                **{"median_" + k: median(k) for k in
                   ("goodput_mbps", "p50_ms", "p95_ms", "p99_ms", "cpu_ms", "peak_rss_kib")})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    target = parser.add_mutually_exclusive_group()
    target.add_argument("--remote", nargs=2, metavar=("IP", "PORT"),
                        help="existing pulse_node on a trusted test network")
    target.add_argument("--ipv6", action="store_true", help="use IPv6 loopback")
    target.add_argument("--netem", choices=LINKS, help="create two Linux network namespaces")
    parser.add_argument("--bin-dir", type=Path, default=ROOT / "build/release")
    parser.add_argument("--out", type=Path, default=ROOT / "build/stress")
    parser.add_argument("--cases", choices=CASES, nargs="+", default=["steady"])
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--duration-ms", type=int, default=3000)
    parser.add_argument("--deadline-ms", type=int, default=200)
    parser.add_argument("--drain-ms", type=int, default=2500)
    args = parser.parse_args()
    if not 1 <= args.repeat <= 100 or len(set(args.cases)) != len(args.cases):
        parser.error("use 1–100 repeats and distinct cases")
    if not (1 <= args.duration_ms <= 3600000 and 1 <= args.deadline_ms <= args.drain_ms <= 60000):
        parser.error("duration must be 1–3600000 ms and 1 <= deadline <= drain <= 60000 ms")
    for name in args.cases:
        peers, _, hz, burst = CASES[name]
        if ((args.duration_ms * hz + 999) // 1000) * peers * burst > 2000000:
            parser.error(f"{name} exceeds the limit of 2000000 requests per run")
    raw, summary = [], []
    for name in args.cases:
        runs = []
        for repeat in range(1, args.repeat + 1):
            row = trial(args, name, repeat)
            runs.append(row)
            print(f"{name} {repeat}   {row['echoed']}/{row['planned']} echoed   "
                  f"{row['full']} full   {row['missing']} missing   "
                  f"{row['goodput_mbps']:.3f} Mbps", flush=True)
        raw.extend(runs)
        summary.append(summarize(runs))
    args.out.mkdir(parents=True, exist_ok=True)
    write(args.out / "stress_runs.csv", raw)
    write(args.out / "stress_summary.csv", summary)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
