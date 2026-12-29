# C++ transport and scheduler performance

The [benchmark driver](performance.cpp) compares the implementation in this revision with [44bb7e9](https://github.com/Abhiram8532/PulseRoute/commit/44bb7e9e2b6e9d9932dcc33e3578e23acbf1c812), the original network API implementation on main. Both builds use the same wire protocol, default pacing, queue limits and delivery checks.

[Raw measurements](results/performance_runs.csv) · [Medians](results/performance_summary.csv) · [Batching semantics](../docs/NETWORK.md#udp-batching)

## Results

Rates count delivered application messages per second for UDP workloads and dispatches per second for queue workloads. The factor divides the two median rates. The final column counts pairs in which the optimized run finished sooner.

| Workload | Before | After | Factor | Faster pairs |
|---|---:|---:|---:|---:|
| Single | 15,657 | 20,319 | 1.30× | 9/12 |
| Burst | 91,981 | 133,827 | 1.45× | 10/12 |
| Fragment | 12,213 | 18,373 | 1.50× | 11/12 |
| Adaptive | 225,865 | 378,061 | 1.67× | 11/12 |
| Adaptive 2.0 | 226,675 | 242,569 | 1.07× | 9/12 |
| WFQ | 268,857 | 1,033,484 | 3.84× | 12/12 |
| EDF | 670,902 | 1,101,098 | 1.64× | 12/12 |
| FIFO | 437,740 | 816,040 | 1.86× | 11/12 |

All 192 runs completed with matching operation counts and output digests within each workload. The size of the gains varied across pairs.

- **UDP batching** reduced send calls per message from 2.00 to 0.137 in the burst workload, including ACKs. With only one active session that count stayed at 2.00. Single-session median round latency changed little (21.33 to 21.46 µs).
- **Memory** measurements show fewer scalar allocations per message, from 20 to 8 for single messages and 69.9 to 22.8 for fragmented messages. Each socket reserves 38,400 wire bytes up front plus metadata. Median peak RSS increased by 30 KiB for burst traffic and decreased by 432 KiB for fragmented traffic.
- **Queue dispatch** benefited most under WFQ, where CPU time fell from 3,722 to 972 ns per operation and scalar allocations fell from 6.97 to 1.85. The deadline index also avoids scanning the queue on polls when nothing expires.

## Workloads

- **Single** sends a reliable 512-byte message for 1,000 rounds. **Burst** uses 16 simultaneous sessions and 200 rounds. **Fragment** uses four simultaneous sessions, each sending 4,096 bytes in four datagrams, for 1,000 rounds.
- A client and server share one thread and poll nonblocking IPv4 loopback sockets. Each timed round starts before admission and ends after all payloads match, every stream arrives once and the client has drained all outstanding messages. Eight warm-up rounds precede measurement. The p50, p95 and p99 columns measure a whole round in nanoseconds. Short runs, congestion control, polling and host scheduling can all affect these percentiles.
- Each **scheduler** run starts with 128 queued 512-byte messages over eight streams. It expires, refills and dispatches 20,000 times with 10 µs of simulated time between decisions. Deadlines vary between 10 and 15 ms. The driver hashes packet IDs and the next deadline after each selection. Comparison stops on mismatched operation counts or digests.

## Method

The published run used GCC 14.2, C++20, `-O3 -DNDEBUG`, Linux 6.18.64 on an AMD EPYC 7763 cloud host. Both programs ran on logical CPU 2. Each case has 12 pairs of fresh processes, alternating which build runs first. The table reports medians across runs, with rates calculated per run. Timings include the same lightweight counters on both builds. Shared-host timing varies. These measurements do not predict WAN throughput or guaranteed latency.

GNU linker wrappers count scalar `operator new(size_t)` calls and requested bytes in the driver and static library, excluding allocations inside shared libraries and direct calls to other allocators. This measures allocation traffic. Peak RSS comes from process-wide `VmHWM`, including startup and warm-up. Socket counters include data, ACKs, probes, retries and empty polls. Process CPU time includes kernel work charged to the process.

## Reproduce

Run from a full Git clone with the baseline commit available, on x86-64 Linux or WSL 2 with GCC, Ninja, CMake, Git and Python 3.10+. The script builds both libraries in a new directory under `build/`, using the current working tree for the second build.

```bash
bash scripts/profile.sh --cpu 2 --pairs 12
```

Choose an available logical CPU or omit `--cpu` to allow migration. The script prints the results directory and leaves both drivers there for further profiling. The [comparison script](performance.py) writes new files in that directory and leaves the published CSVs untouched. Timing differences do not gate CI.

## Weighted fair queueing CPU profile

![Before and after WFQ CPU flame graphs](results/wfq.svg)

Each graph starts at the scheduler and grows upward toward callees. Width is the share of samples in that run containing the stack prefix. Orange marks queue methods. The graphs normalize each run separately, so use the table above for absolute costs. The [renderer](flames.py) groups standard library frames, shortens symbols, merges adjacent identical labels and skips samples outside the scheduler. Compiler inlining can attribute work to the caller.

The old idle-stream cleanup appeared in 672 of 2,108 samples (31.9%). Maintaining per-stream counts removed that pass. Candidate selection now accounts for 451 of 659 samples (68.4%), making it the largest remaining share. These profiles cover the scheduler alone and were captured before the final network-only reassembly change.

These runs use separate sampling instrumentation. Install optional tools with `sudo apt install google-perftools libgoogle-perftools-dev`. Set `out` to the directory printed by the comparison script.

```bash
for version in before after; do
  taskset -c 2 env LD_PRELOAD=libprofiler.so.0 CPUPROFILE_FREQUENCY=500 \
    CPUPROFILE="$out/$version.prof" "$out/$version" wfq 2000000
  google-pprof --collapsed "$out/$version" "$out/$version.prof" > "$out/$version.folded"
done
python3 benchmarks/flames.py "$out"
```
