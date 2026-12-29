"""Two independent Linux kernels on a private QEMU Ethernet link."""
from contextlib import ExitStack
import csv
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/guests"
KERNEL = ROOT / "build/guest-kernel"
sys.path.insert(0, str(ROOT / "benchmarks"))
import stress


def install(root, source):
    dest = root / source.lstrip("/")
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(source, dest)


def image(root):
    for name in ("bin", "dev", "proc", "sys", "tmp", "run"):
        (root / name).mkdir()
    shutil.copy(shutil.which("busybox"), root / "bin/busybox")
    (root / "bin/sh").symlink_to("busybox")
    for name in ("pulse_node", "pulse_load"):
        binary = ROOT / "build/release" / name
        shutil.copy(binary, root / "bin" / name)
        for entry in subprocess.check_output(["ldd", binary], text=True).split():
            if entry.startswith("/"):
                install(root, entry)

    modules = []
    for driver in ("virtio_pci", "virtio_net", "virtio_rng"):
        lines = subprocess.check_output(
            ["modprobe", "--show-depends", "-S", os.environ["KERNEL_RELEASE"], driver],
            text=True).splitlines()
        for line in lines:
            if not line.startswith("insmod "):
                continue
            path = line.split()[1]
            if path in modules:
                continue
            modules.append(path)
            dest = root / f"m{len(modules)}.ko"
            if path.endswith(".ko"):
                shutil.copy(path, dest)
            else:
                with dest.open("wb") as out:
                    subprocess.run(["zstd", "-dc", path], stdout=out, check=True)
    init = root / "init"
    commands = [f"insmod /m{i+1}.ko" for i in range(len(modules))]
    init.write_text("""#!/bin/sh
export PATH=/bin
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
""" + "\n".join(commands) + """
ip link set lo up
ip link set eth0 up
echo BOOT_ID $(cat /proc/sys/kernel/random/boot_id)
if grep -q 'role=server' /proc/cmdline; then
  ip addr add 192.0.2.1/30 dev eth0
  pulse_node serve 192.0.2.1 9000
else
  ip addr add 192.0.2.2/30 dev eth0
  pulse_load 192.0.2.1 9000 4 512 20 1 3000 200 2500 && echo CLIENT_DONE
fi
poweroff -f
""")
    init.chmod(0o755)
    archive = root.parent / "guest.cpio"
    with archive.open("wb") as out:
        names = "\n".join(str(p.relative_to(root)) for p in root.rglob("*")) + "\n"
        subprocess.run(["cpio", "-o", "-H", "newc", "--owner=0:0"], cwd=root,
                       input=names.encode(), stdout=out, check=True)
    return archive


def stop(proc):
    if proc.poll() is None:
        proc.kill()
    proc.wait()


def start(stack, role, link, archive):
    log = OUT / (role + ".log")
    console = stack.enter_context(log.open("wb"))
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
    command = ["qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none",
               "-serial", "stdio", "-m", "512M", "-accel", "kvm" if kvm else "tcg",
               "-cpu", "host" if kvm else "max", "-kernel", KERNEL, "-initrd", archive,
               "-append", f"console=ttyS0 panic=1 net.ifnames=0 role={role}",
               "-netdev", f"socket,id=link,fd={link.fileno()}",
               "-device", "virtio-net-pci,netdev=link,mac=52:54:00:12:34:" +
               ("01" if role == "server" else "02"), "-device", "virtio-rng-pci"]
    proc = subprocess.Popen(command, stdout=console, stderr=console,
                            pass_fds=(link.fileno(),), stdin=subprocess.DEVNULL)
    stack.callback(stop, proc)
    return proc, log


def wait_for(proc, log, marker):
    end = time.monotonic() + 120
    while time.monotonic() < end:
        lines = log.read_text(errors="replace").splitlines()
        if marker in lines:
            return lines
        if proc.poll() is not None:
            break
        time.sleep(.25)
    raise RuntimeError(f"Missing {marker} in {log}\n" + "\n".join(lines[-25:]))


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
        root = Path(folder) / "root"
        root.mkdir()
        archive = image(root)
        a, b = socket.socketpair()
        with a, b:
            server = start(stack, "server", a, archive)
            first = wait_for(*server, "READY 9000")
            client = start(stack, "client", b, archive)
        second = wait_for(*client, "CLIENT_DONE")
        ids = {next(line for line in lines if line.startswith("BOOT_ID "))
               for lines in (first, second)}
        if len(ids) != 2:
            raise RuntimeError("expected two boot IDs")
        index = next(i for i, line in enumerate(second) if line.startswith("planned,"))
        record = second[index:index + 2]
        row = stress.parse_record(next(csv.DictReader(record)))
        if row["planned"] != 240 or row["min_peer_echoes"] < 1:
            raise AssertionError(row)
        (OUT / "guest.csv").write_text("\n".join(record) + "\n")
        print("Independent guest boots", sorted(ids))
        print("Two-guest UDP", row)


if __name__ == "__main__":
    main()
