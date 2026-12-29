"""Fail-closed checks locally, real WireGuard peers in the privileged CI lab."""
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def invalid(binary):
    for name in ("", "lo", "pr-missing", "x" * 20):
        result = subprocess.run([binary, "serve", "127.0.0.1", "0"],
                                env={**os.environ, "PULSE_WIREGUARD": name},
                                capture_output=True, timeout=4)
        if result.returncode != 1 or b"READY" in result.stdout:
            raise AssertionError("unsafe device accepted")


def tunnel():
    sys.path[:0] = [str(ROOT / "benchmarks"), str(ROOT / "tests")]
    from lab import network_pair, run
    from network import echo

    with network_pair((10000, 5000, 0, 0)) as (names, hosts):
        commands = [["ip", "netns", "exec", name] for name in names]
        addresses = ["10.44.0.1", "10.44.0.2"]
        public = []
        for cmd in commands:
            run(*cmd, "ip", "link", "add", "wg0", "type", "wireguard")
            key = subprocess.check_output(["wg", "genkey"])
            subprocess.run([*cmd, "wg", "set", "wg0", "private-key", "/dev/stdin",
                            "listen-port", "51820"], input=key, check=True)
            public.append(subprocess.check_output(["wg", "pubkey"], input=key).decode().strip())
        for i, cmd in enumerate(commands):
            run(*cmd, "wg", "set", "wg0", "peer", public[1-i],
                "allowed-ips", addresses[1-i] + "/32", "endpoint", hosts[1-i] + ":51820")
            run(*cmd, "ip", "addr", "add", addresses[i] + "/30", "dev", "wg0")
            run(*cmd, "ip", "link", "set", "wg0", "up")
        echo(ROOT / "build/release/pulse_node", addresses[0],
             *(cmd + ["env", "PULSE_WIREGUARD=wg0"] for cmd in commands))
        for cmd in commands:
            handshake = subprocess.check_output([*cmd, "wg", "show", "wg0", "latest-handshakes"])
            if int(handshake.split()[1]) <= 0:
                raise AssertionError("no authenticated peer handshake")
        print("Verified kernel WireGuard handshakes and three protected echoes")


if __name__ == "__main__":
    if sys.argv[1] == "tunnel":
        tunnel()
    else:
        invalid(sys.argv[1])
