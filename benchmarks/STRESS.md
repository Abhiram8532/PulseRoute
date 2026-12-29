# UDP load and stress tests

The `pulse_load` client sends reliable binary requests on a fixed schedule to the public `pulse_node` echo server. Each process runs the production `Node` API with Adaptive 2.0. Only a complete, byte-for-byte matching response on the expected session and stream counts as a successful round trip. A transport ACK alone earns no credit.

## Reproduce on Linux or WSL 2

Use Python 3.12 and its standard library. Build the tools from the project root, or skip the build when using the extracted Linux artifact from main.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target pulse_node pulse_load
```

The runner starts a fresh server on an ephemeral port for each local trial. It stops the server when the client finishes or fails. No elevated privileges are needed for loopback. Add `--ipv6` to use `::1`.

```bash
python3 benchmarks/stress.py --cases steady concurrent fragment fanout overload \
  --repeat 3 --out build/stress
python3 benchmarks/stress.py --cases concurrent --duration-ms 60000 --out build/soak
```

| Case | Sessions | Bytes per request | Requests per session | What it exercises |
|---|---:|---:|---|---|
| steady | 1 | 128 | 200 per second | A single stream of small messages |
| concurrent | 16 | 512 | 100 per second | Independent sessions sharing one socket |
| fragment | 4 | 4,096 | 20 per second | Four fragments in each direction per request |
| fanout | 64 | 64 | 10 per second | The default peer limit |
| overload | 1 | 256 | 160 every 500 ms | Admission when a burst exceeds the 128-packet queue |

The load client starts after every session opens. It uses a monotonic clock and polls for socket readiness, transport timers and scheduled sends. It offers a whole tick before polling again. If the process falls behind, it catches up until the send period ends and records any unoffered requests as skipped. Replies never control the offered rate.

## Recorded results

These measurements used two processes on IPv4 loopback on one shared AMD EPYC 7763 Linux 6.18.64 host with GCC 14.2, CMake Release and no injected impairments. Counts sum three 3-second runs per case. Goodput and p95 are medians across runs. This experiment measures response to a specified load. It does not establish maximum link capacity or predict performance across a physical network.

| Case | Planned | Echoed | Within 200 ms | Client retries | Mbps | p95 (ms) |
|---|---:|---:|---:|---:|---:|---:|
| Steady | 1,800 | 1,795 | 1,795 | 0 | 0.205 | 15.55 |
| Concurrent | 14,400 | 14,400 | 14,400 | 0 | 6.552 | 11.63 |
| Fragment | 720 | 720 | 621 | 15 | 2.619 | 29.87 |
| Fanout | 5,760 | 5,760 | 5,696 | 16 | 0.328 | 43.89 |
| Overload | 2,880 | 2,304 | 2,290 | 0 | 0.524 | 86.56 |

- Five steady requests missed the client send window. In overload, each burst filled the queue and 32 requests were rejected. All 2,304 admitted requests came back.
- The second fragment run had a p95 of 851.23 ms, 15 client retries and 99 late responses. The other two runs had p95 values below 30 ms. The median alone hides this variation.
- A separate **60-second run** sent 6,000 requests on each of 16 sessions. All 96,000 came back, 95,159 within 200 ms (99.12%). Client retries totaled 100. The p50, p95 and p99 were 2.79, 32.08 and 157.47 ms. This run crosses the 4,096-packet receive history on every session.

[Raw trials](results/stress_runs.csv) · [Summary](results/stress_summary.csv) · [60-second trial](results/soak/stress_runs.csv) · [60-second summary](results/soak/stress_summary.csv)

## Across two hosts

Use a trusted, isolated network you control. The echo server accepts unauthenticated plaintext. Bind only to the intended interface and permit UDP from the test client. Replace the documentation address below with the server's reachable IPv4 or IPv6 literal. On the server, run

```bash
build/release/pulse_node serve 192.0.2.10 9000
```

After the server prints `READY 9000`, run this on the client. Both ends should use the same revision. Stop the server with Ctrl+C after testing.

```bash
python3 benchmarks/stress.py --remote 192.0.2.10 9000 --cases concurrent \
  --duration-ms 10000 --deadline-ms 200 --drain-ms 2500 --out build/lan
```

The runner leaves a remote server running. Use a dedicated server for the 64-session trial. Allow idle peers to expire between trials if close packets are lost. A WSL 2 guest behind NAT can initiate tests. Hosting requires an address reachable from the client and Windows firewall rules allowing the selected UDP port.

For a custom workload, run the client directly against an existing server. Its arguments are `IP PORT PEERS BYTES HZ BURST DURATION_MS DEADLINE_MS DRAIN_MS`. For example, `build/release/pulse_load 127.0.0.1 9000 4 512 50 2 3000 200 2500` sends two requests per session at each of 50 ticks per second. Runs are bounded to 64 peers, 74,048 bytes per message and two million planned requests. Request payloads have a four-byte ID. Invalid parameters, handshake failures, unexpected disconnects and corrupt or duplicate replies fail the process.

## Controlled network conditions

On a disposable Linux host with Python 3.12, iproute2, veth, NetEm, CAP_NET_ADMIN and CAP_SYS_ADMIN, the runner creates two temporary network namespaces. Each process has its own IP stack. A virtual Ethernet pair applies bandwidth, delay, jitter and loss to both directions. For example, after reviewing the code and building both binaries, run

```bash
sudo unshare --net --mount --propagation private /usr/bin/python3 \
  benchmarks/stress.py --netem jitter --cases steady fragment --out build/jitter
```

The available fixed profiles are ideal, moderate, poor, severe and satellite from the scheduler experiments. The additional jitter profile applies 10 Mbps, 10 ms delay with 3 ms jitter and 1% loss per direction. Kernel loss draws vary. On pushes to main, GitHub Actions exercises ideal, jitter and moderate profiles and publishes their CSVs as a separate `PulseRoute-netem-<commit>` artifact. The tests check progress and accounting without hard-coded speed thresholds.

## Reading the CSVs

Each invocation replaces `stress_runs.csv` and `stress_summary.csv` in its output folder. Use separate folders for different experiments.

- **Accounting.** Planned requests equal skipped plus offered. Offered equals full plus accepted. Accepted equals echoed plus missing. Missing means an admitted request lacked a validated reply by the cutoff. This includes both directions, expiry and possible server backpressure. It cannot establish packet loss by itself.
- **Timing.** The default send period is 3 seconds. The client drains for up to 2.5 more seconds, ending early when all admitted requests have replies. The client request lifetime is 2 seconds. The server gives each response 5 seconds. The 200 ms application deadline measures from the scheduled tick to receipt, including any load generator delay. Echo and timely ratios use all planned requests as the denominator.
- **Latency.** Nearest-rank p50, p95 and p99 measure from submission to receipt on the client's clock, including queues, reassembly and server processing. No clock synchronization is needed. Runs with zero echoes have blank percentiles. Summary latencies are medians of per-run percentiles among runs with replies.
- **Throughput.** Goodput counts echoed application payload bits once per round trip divided by the actual measurement period including drain. Connection setup is recorded separately. The minimum per-peer echo count helps identify a starved session.
- **Resources.** Data and retry packet counts cover client transmissions, including individual fragments and excluding probes. Retries are a subset of data packets. Queue expiry counts unsent client packets. CPU milliseconds cover client measurement and drain. Peak resident memory comes from the client process's Linux VmHWM and includes the request tracking arrays.
