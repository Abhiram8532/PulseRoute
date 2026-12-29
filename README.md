# PulseRoute

[![Linux CI](https://github.com/Abhiram8532/PulseRoute/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Abhiram8532/PulseRoute/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/Abhiram8532/PulseRoute?label=release)](https://github.com/Abhiram8532/PulseRoute/releases/latest)

**Deadline-aware UDP transport for C++20 on Linux.** PulseRoute schedules messages by their remaining lifetime, size and expected value. It can replace a queued position update, retry an unacknowledged alert while it can still arrive on time, or move traffic to a second path after a failure.

[Network API](docs/NETWORK.md) · [Loopback client](docs/CLIENT.md) · [Wire protocol](docs/PROTOCOL.md) · [Architecture](docs/DESIGN.md) · [Benchmarks](benchmarks/README.md) · [Verification](docs/VERIFICATION.md)

**[Network sessions](docs/NETWORK.md)** support concurrent IPv4 and IPv6 clients, two-way messages, automatic reconnection and optional two-path failover. Plain UDP is for trusted networks. [Require WireGuard](docs/SECURITY.md) on both hosts for authenticated encryption.

**[Adaptive Scheduler 2.0](benchmarks/SCHEDULER.md)** is an opt-in policy. It recovers timing feedback after message expiry and schedules fragmented messages by their remaining cost. The v1.1 release and the default client still use the original adaptive scheduler.

**[Technical report · v2.0](docs/PulseRoute-v2.0-Report.pdf)** · [Predictive routing study](benchmarks/MULTIPATH.md#predictive-routing-experiment) · [Command-line demo](docs/DEMO.md) · [Release notes](docs/RELEASE.md)

## Quick start

On Ubuntu 24.04 or [Windows with WSL 2](docs/SETUP.md), run the following in Bash. The examples use local UDP sockets and need no external service.

```bash
sudo apt update
sudo apt install -y git build-essential cmake ninja-build python3
git clone https://github.com/Abhiram8532/PulseRoute.git
cd PulseRoute
python3 scripts/demo.py
```

The demo builds the C++ targets, sends three messages, drops an acknowledgment and verifies that the receiver delivers the retried message once. It then replays 60 simulation trials against the checked-in results and exercises a full queue with a second process. See [expected output and interpretation](docs/DEMO.md).

## Exchange messages between processes

Build the [network example](apps/node.cpp) from the current source tree.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target pulse_node
./build/release/pulse_node serve 127.0.0.1 9000
```

After the server prints `READY 9000`, run this in another terminal from the repository root.

```bash
./build/release/pulse_node request 127.0.0.1 9000 "vehicle 7 online"
```

The client verifies and prints the echoed message. Use `::1` for IPv6 or a reachable private address on a second machine. See the [network guide](docs/NETWORK.md) for WSL 2, event loops, two-path configuration and session limits.

## Use the library

For two-way traffic, use [`pulse::Node`](include/pulseroute/network.hpp). For a one-way loopback session, build the [complete client example](examples/session.cpp) and run it locally.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target session_example
./build/release/session_example
```

The example sends a 4,096-byte message across four datagrams. After the session opens, the application submits the payload and delivery requirements in one call.

```cpp
using namespace std::chrono_literals;

auto status = client.send(payload, {
    .stream = 7,
    .priority = 20,
    .lifetime = 2s,
    .reliable = true,
});
```

The return value reports queue admission. The application drives both peers with `poll()` and checks the receiver for complete messages. See the [client guide](docs/CLIENT.md) for backpressure, retries and shutdown.

Other CMake projects can link `PulseRoute::pulseroute` through `add_subdirectory` or an installed package. The library has no Python dependency.

## Transport capabilities

| Component | Behavior |
|---|---|
| Scheduling | FIFO, strict priority, earliest deadline first, weighted fair queueing and two adaptive policies |
| Reliability | Per-packet ACKs, bounded retries, duplicate suppression and optional arrival-time checks |
| Flow control | Bounded queues, per-stream replacement, byte-based AIMD and packet pacing |
| Telemetry | Smoothed RTT, RTT jitter, queue delay, timeout ratio and acknowledged delivery rate |
| Multipath | Independent path probes, failover and selective replication through the [two-path API](benchmarks/MULTIPATH.md) |

The original `Client` and `SessionReceiver` use loopback. The `Node` API supports network peers and integrates the multipath controller. The benchmark drivers support simulated links, connected UDP sockets and Linux network namespaces. WireGuard protects host-to-host traffic when configured. Duplicate history is session-local and deadlines are best effort.

## Real UDP load tests

The [load and stress suite](benchmarks/STRESS.md) runs separate client and server processes over loopback, Linux NetEm or a trusted network. It exercises up to 64 sessions, fragmented messages and queue overload. In a 60-second Linux loopback trial, all **96,000 requests** returned across 16 sessions and **99.12%** met the 200 ms round-trip deadline.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target pulse_node pulse_load
python3 benchmarks/stress.py --cases steady concurrent fragment fanout overload
```

The runner starts and stops a local echo server and writes CSVs to `build/stress/`. See the [per-run results](benchmarks/results/stress_runs.csv) for queue rejections, missed send slots and latency variation.

## C++ performance

On Linux loopback with 16 simultaneous sessions, the batched UDP transport delivered **133,827 messages/s**, up from 91,981 in the previous implementation. Weighted fair queueing dispatched **3.84×** as many packets per second in a separate queue benchmark. Each socket reserves 38,400 bytes for reusable wire buffers plus metadata. See the [performance report](benchmarks/PERFORMANCE.md) for the 12 paired runs per workload, latency, allocation counts, CPU profiles and reproduction steps.

## Benchmark results

The benchmark suite covers **180 scheduling trials and 80 multipath trials**. Each scenario uses five paired seeds. Timely utility measures the share of offered message value that reaches the receiver by deadline.

| Simulated scenario | Observation |
|---|---|
| Changing bandwidth, delay and loss | Adaptive delivered 51.54% of utility on time, versus 50.31% for priority, 45.60% for weighted fair queueing and 9.92% for FIFO. |
| Temporary outage on path A | Adaptive routing met 86% of brake deadlines. Path B alone met 76.8% and path A alone met 56%. |
| Lossy links with critical copies | On-time alerts rose from 212 to 243 of 250. Forward traffic increased by 84.8%. |

Among the five v1.1 schedulers, the original adaptive policy led on mean timely utility in four of six profiles. FIFO led on the poor link and priority on the satellite-like link. These are synthetic measurements. The [scheduling study](benchmarks/README.md) and [multipath study](benchmarks/MULTIPATH.md) describe the workloads, controls and limitations.

The [30-seed comparison](benchmarks/SCHEDULER.md) found usable RTT feedback in all 60 poor and satellite-like trials with Adaptive 2.0, up from zero. Timely utility rose from 39.61% to 49.96% under moderate congestion but fell from 50.81% to 44.16% on the dynamic link. The study includes six controlled variants to separate the effects of ranking, feedback and pacing.

## Benchmark explorer

![PulseRoute showing the v1.1 scheduling policies on a dynamic link](dashboard/preview.png)

The dashboard reads the [recorded trials](benchmarks/results) directly. Filter by scenario, policy and seed, compare latency and deadlines, or export the selected trials as CSV. The **Load tests** view compares the recorded stress trials and C++ optimization results. Run a five-second loopback test to chart live requests, echoes and smoothed RTT and inspect the retry count. Build `pulse_node`, `pulse_load` and `pulse_bench` with the demo first for live measurements.

```bash
sudo apt install -y python3-venv
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r Requirements.txt
python -m streamlit run dashboard/app.py
```

Open [localhost:8501](http://localhost:8501). The live check runs on the machine hosting Streamlit.

## Verification

```bash
# With the dashboard environment activated
bash scripts/verify.sh release
bash scripts/verify.sh sanitizers
```

The release checks build an external CMake consumer, test transport and dashboard behavior, and compare deterministic replay outputs byte for byte. The sanitizer build repeats the transport suite with AddressSanitizer and UndefinedBehaviorSanitizer.

[Build and test guide](docs/VERIFICATION.md) · [CLI reference](docs/TRANSPORT.md) · [Original v1.0 study, PDF](docs/PulseRoute-v1.0-Report.pdf) · [Releases](https://github.com/Abhiram8532/PulseRoute/releases)
