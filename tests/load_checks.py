"""Process tests for the public UDP stress driver. No root or Internet access."""
from concurrent.futures import ThreadPoolExecutor
import csv
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "benchmarks"))
import stress


def require(condition, explanation):
    if not condition:
        raise AssertionError(explanation)


def delivery(folder, case):
    family = "::1" if case == "fragment" else "127.0.0.1"
    # One tick, including the largest session count and a burst larger than
    # queue capacity. No CPU speed or wall-clock throughput threshold.
    peers, size, _, burst = stress.CASES[case]
    with stress.server(folder / "pulse_node", family) as endpoint:
        row = stress.measure(folder / "pulse_load", endpoint, (peers, size, 1, burst),
                             700, 200, 3000)
    require(row["planned"] == peers * burst and not row["skipped"], row)
    require(row["full"] == (32 if case == "overload" else 0), row)
    require(row["min_peer_echoes"] and row["echoed"] == row["accepted"], row)
    require(row["data_packets"] >= row["echoed"] * (4 if case == "fragment" else 1), row)
    require(row["goodput_mbps"] > 0 and row["peak_rss_kib"] > 1, row)


def relay(folder, case):
    # Retain the handshake, probes and ACKs. Affect only application DATA.
    with stress.server(folder / "pulse_node", "127.0.0.1") as endpoint, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as proxy, \
            ThreadPoolExecutor(1) as pool:
        proxy.bind(("127.0.0.1", 0))
        proxy.settimeout(.05)
        client = None
        affected = 0
        job = pool.submit(stress.measure, folder / "pulse_load", proxy.getsockname(),
                          (1, 64, 1, 1), 300, 100, 1200)
        while not job.done():
            try:
                frame, source = proxy.recvfrom(1500)
            except TimeoutError:
                continue
            inbound = source == endpoint
            if not inbound:
                client = source
            if frame[12:16] == b"PN\x01\x04":
                if not inbound and (case == "blackout" or (case == "retry" and not affected)):
                    affected += 1
                    continue
                if inbound and case == "corrupt":
                    frame = frame[:-1] + bytes([frame[-1] ^ 1])
                    affected += 1
            proxy.sendto(frame, client if inbound else endpoint)
        require(affected, "relay did not see DATA")
        if case == "corrupt":
            try:
                job.result()
            except subprocess.CalledProcessError as exc:
                require(exc.returncode == 1, exc)
                return
            raise AssertionError("corrupt response was accepted")
        row = job.result()
        require(row["retry_packets"] >= 1, row)
        if case == "blackout":
            require(row["missing"] == 1 and row["p99_ms"] is None, row)
            require(row["timely"] == row["echoed"] == 0, row)
        else:
            require(row["echoed"] == 1 and not row["missing"], row)


def report(folder):
    with tempfile.TemporaryDirectory() as tmp, \
            stress.server(folder / "pulse_node", "127.0.0.1") as endpoint:
        subprocess.run([sys.executable, ROOT / "benchmarks/stress.py", "--bin-dir", folder,
                        "--out", tmp, "--remote", endpoint[0], str(endpoint[1]),
                        "--duration-ms", "250", "--repeat", "2"], check=True, timeout=20)
        with (Path(tmp) / "stress_runs.csv").open() as f:
            rows = list(csv.DictReader(f))
        with (Path(tmp) / "stress_summary.csv").open() as f:
            summary, = csv.DictReader(f)
        require(len(rows) == 2 and summary["mode"] == "remote", summary)
        require(int(summary["planned"]) == 100, summary)
        for key in ("echoed", "accepted", "full", "missing", "timely"):
            require(int(summary[key]) == sum(int(r[key]) for r in rows), summary)
        require(float(summary["echo_ratio"]) == int(summary["echoed"]) / 100, summary)
        require(summary["runs_with_echoes"] == "2", summary)


def archive():
    # Recompute the published medians from individual runs. Wall-clock
    # performance itself is deliberately not an assertion.
    for suffix in ("", "/soak"):
        folder = ROOT / ("benchmarks/results" + suffix)
        with (folder / "stress_runs.csv").open() as stream:
            raw = list(csv.DictReader(stream))
        with (folder / "stress_summary.csv").open() as stream:
            summary = list(csv.DictReader(stream))
        expected = ["concurrent"] if suffix else list(stress.CASES)
        require([r["case"] for r in summary] == expected, summary)
        require(set(r["case"] for r in raw) == set(expected), "unexpected cases")
        for published in summary:
            runs = []
            for r in raw:
                if r["case"] != published["case"]:
                    continue
                split = list(r).index("planned")
                keys = list(r)
                config = {k: r[k] for k in keys[:split]}
                runs.append({**config, **stress.parse_record({k: r[k] for k in keys[split:]})})
            require([int(r["run"]) for r in runs] == ([1] if suffix else [1, 2, 3]), runs)
            recalculated = {k: str(v) if v is not None else ""
                            for k, v in stress.summarize(runs).items()}
            require(recalculated == published, recalculated)


def limits(folder):
    for invalid in ((65, 128, 10), (1, 74049, 10), (64, 64, 10000)):
        result = subprocess.run([folder / "pulse_load", "127.0.0.1", "1", *map(str, invalid),
                                 "1", "5000", "200", "500"], timeout=4)
        require(result.returncode == 1, invalid)


if __name__ == "__main__":
    folder, case = Path(sys.argv[1]).resolve(), sys.argv[2]
    if case in ("fragment", "fanout", "overload"):
        delivery(folder, case)
    elif case in ("retry", "blackout", "corrupt"):
        relay(folder, case)
    elif case == "report":
        report(folder)
    elif case == "archive":
        archive()
    elif case == "limits":
        limits(folder)
    else:
        raise ValueError(case)
