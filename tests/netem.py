"""Exercise network sessions and benchmark drivers on a disposable Linux NetEm host."""
import csv
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def trial(folder, *, multipath=False, blackout=False):
    binary = "pulse_paths" if multipath else "pulse_bench"
    driver = "paths.py" if multipath else "run.py"
    args = [sys.executable, ROOT / "benchmarks" / driver,
            "--binary", ROOT / "build/release" / binary,
            "--out", folder, "--mode", "netem", "--seeds", "11", "--duration-ms", "500"]
    if multipath:
        args += ["--scenarios", "asymmetric"]
    else:
        loss = "1000000" if blackout else "0"
        args += ["--custom", "10000", "5000", "0", loss, "--policies", "adaptive", "adaptive_v2"]
    subprocess.run(args, check=True, timeout=60)
    with (folder / ("path_runs.csv" if multipath else "runs.csv")).open() as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) != (4 if multipath else 2):
        raise AssertionError("unexpected number of NetEm trials")
    for row in rows:
        if row["mode"] != "netem" or (int(row["delivered"]) == 0) != blackout:
            raise AssertionError(row)
        if row.get("policy") == "adaptive_v2" and (int(row["rtt_samples"]) == 0) != blackout:
            raise AssertionError(row)
        if multipath and row["routing"] == "adaptive":
            if min(int(row[key]) for key in ("a_samples", "b_samples")) < 1:
                raise AssertionError(row)


def network_sessions():
    # Both processes use the installed-style CLI with independent network stacks.
    sys.path.insert(0, str(ROOT / "benchmarks"))
    sys.path.insert(0, str(ROOT / "tests"))
    from lab import network_pair, run
    from network import echo

    with network_pair((10000, 5000, 0, 0)) as (names, hosts):
        prefixes = [["ip", "netns", "exec", name] for name in names]
        binary = ROOT / "build/release/pulse_node"
        echo(binary, hosts[0], *prefixes)
        for i, name in enumerate(names):
            run("ip", "-n", name, "-6", "address", "add", f"2001:db8::{i+1}/64",
                "dev", f"pr{i}", "nodad")
        echo(binary, "2001:db8::1", *prefixes)


def stress_trials():
    # Use the same public benchmark runner as a local or remote trial. The
    # namespace lab applies impairments to both requests and responses.
    for profile, cases in (("ideal", ["concurrent", "overload"]),
                           ("jitter", ["steady", "fragment"]),
                           ("moderate", ["steady"])):
        folder = ROOT / "build/netem" / profile
        subprocess.run([sys.executable, ROOT / "benchmarks/stress.py",
                        "--netem", profile, "--cases", *cases,
                        "--duration-ms", "1500", "--out", folder],
                       check=True, timeout=60)
        with (folder / "stress_runs.csv").open() as stream:
            rows = list(csv.DictReader(stream))
        if [r["case"] for r in rows] != cases:
            raise AssertionError("missing NetEm workload")
        for row in rows:
            if (row["mode"] != "netem" or row["profile"] != profile
                    or not int(row["echoed"]) or not int(row["min_peer_echoes"])):
                raise AssertionError(row)
            if row["case"] == "overload" and not int(row["full"]):
                raise AssertionError("queue never reached capacity")
            print("NetEm", profile, row["case"], "echoes", row["echoed"],
                  "of", row["planned"], "p95 ms", row["p95_ms"],
                  "client retries", row["retry_packets"], flush=True)


if __name__ == "__main__":
    network_sessions()
    stress_trials()
    with tempfile.TemporaryDirectory() as tmp:
        trial(Path(tmp))
        trial(Path(tmp), blackout=True)
        trial(Path(tmp), multipath=True)
    print("NetEm delivery, total loss and dual-path feedback passed.")
