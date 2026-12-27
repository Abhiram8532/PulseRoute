"""Exercise the public echo tool in separate processes, optionally on two hosts."""
import concurrent.futures
from pathlib import Path
import selectors
import subprocess
import sys


def echo(binary, host, server_prefix=(), client_prefix=()):
    server = subprocess.Popen([*server_prefix, binary, "serve", host, "0"],
                              stdout=subprocess.PIPE, text=True)
    try:
        with selectors.DefaultSelector() as ready:
            ready.register(server.stdout, selectors.EVENT_READ)
            if not ready.select(5):
                raise TimeoutError("server startup")
        line = server.stdout.readline().split()
        if len(line) != 2 or line[0] != 'READY':
            raise AssertionError(line)
        port = line[1]

        def request(text):
            result = subprocess.run([*client_prefix, binary, "request", host, port, text],
                                    capture_output=True, timeout=12, text=True)
            if result.returncode or result.stdout != text + '\n':
                raise AssertionError((host, result.returncode, result.stderr, len(result.stdout)))

        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            list(pool.map(request, ["telemetry", "b" * 4096, "third client"]))
    finally:
        server.terminate()
        server.wait(timeout=5)
    print("Concurrent UDP echo passed on", host)


if __name__ == "__main__":
    echo(Path(sys.argv[1]).resolve(), sys.argv[2])
