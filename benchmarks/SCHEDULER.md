# Adaptive Scheduler 2.0

Use `pulse::Policy::adaptive_v2` to combine extended feedback with message-level scheduling. The original `adaptive` policy remains the default. The study below uses a single path. The [network API](../docs/NETWORK.md) can also select this queue policy within its multipath controller, which has its own probes and path ranking logic.

## What changed in the results

Each value is the mean percentage of offered utility delivered by deadline over **30 paired simulations**. The two policies receive the same workload, seeds and link parameters. The difference is in percentage points.

| Profile | Adaptive v1 | Adaptive 2.0 | Difference | Trials with RTT feedback, v1 → v2 |
|---|---:|---:|---:|---:|
| Ideal | 93.106% | 99.979% | +6.873 | 30 → 30 |
| Moderate | 39.608% | 49.955% | +10.347 | 30 → 30 |
| Poor | 0.188% | 1.973% | +1.786 | 0 → 30 |
| Severe loss | 7.369% | 13.938% | +6.569 | 30 → 30 |
| Satellite-like | 0.074% | 0.448% | +0.374 | 0 → 30 |
| Dynamic | 50.809% | 44.161% | −6.648 | 30 → 30 |

**Where it helps.** The long-delay links now provide measurements even after short-lived messages expire. That alone cannot make an infeasible deadline achievable. For example, the satellite link takes 300 ms one way and the brake stream allows 20 ms.

**Where it costs.** On the dynamic link, v2 lost on timely utility in 29 of 30 pairs. Its mean per-trial P95 arrival latency fell from 512 to 165 ms and its mean Jain fairness index rose from 0.734 to 0.957. These latency figures cover delivered messages only. On the moderate link, mean P95 increased from 507 to 865 ms. Check the mix of delivered streams and the deadline hit rate before interpreting tail latency.

[Raw paired trials](results/ablation_runs.csv) · [Summary and paired standard deviations](results/ablation_summary.csv) · [Workload, metric definitions and link model](README.md)

## How the policy works

1. **Measure the path independently of message deadlines.** With traffic waiting, a 20-byte forward probe can use a pacing slot at most once every 250 ms. Another data dispatch must occur between probes. The sender charges the congestion window, waits up to two seconds and never retries a probe. A probe ACK measures RTT without awarding application bytes or increasing the congestion window. The reverse ACK is 12 bytes.
2. **Use unambiguous late feedback.** Expiry releases flight credit exactly once. The window retains at most 256 timing records without payloads. A matching ACK up to two seconds from transmission can update RTT and the acknowledged delivery-rate estimate once. Retransmitted packets are excluded. The packet stays expired. Two consecutive clean RTTs below 60% of the current smoothed estimate reset the estimate to the latest sample.
3. **Estimate service rate.** The delivery estimator smooths acknowledged bytes over a packet's flight with weight 1/8 on the latest sample. Reliable traffic may represent only a fraction of the load. The extended controller allows exploration at four MTUs per RTT, capped by the congestion window. The rate estimate measures acknowledged traffic and cannot establish physical link capacity.
4. **Rank pending messages.** Only the head fragment competes. The cost includes all remaining queued fragments of the message and their headers. Each dispatch still sends one datagram. If every eligible message appears late, pick the smallest estimated overrun. Estimation errors can leave a packet deliverable.
5. **Give older work a turn.** By default every sixteenth new dispatch prefers the oldest feasible message that has waited at least 100 ms. This limits starvation under continued service. It cannot guarantee delivery before expiry, admission to a full queue or progress through an outage.

For a candidate with remaining lifetime `T` in milliseconds, remaining wire bytes `B`, pacing rate `R` in bits/s and `n` queued fragments, the [ranking function](../src/queue.cpp) uses

```text
ETA        = smoothed_RTT / 2 + 8000 × B / R
slack      = T − ETA
freshness  = 0.5 + 0.5 × T / original_lifetime
confidence = (slack + 1 ms) / (slack + 1 ms + RTT_jitter / 2)
score      = utility × freshness × confidence × (1 − loss)^n × (1 + ETA / T) / B
```

The score applies when slack is nonnegative. Utility defaults to priority. Loss is the observed timeout ratio, squared for reliable traffic with room for a retry timeout and retries enabled. This heuristic assumes independent attempts. It is not a calibrated delivery probability. The estimate omits future window stalls and treats propagation as symmetric. The queue scans at most 128 entries per decision with the standard client.

## Isolating the effects

[The study](ablation.py) runs six profiles × 30 seeds × eight variants, or 1,440 simulations. Each profile uses seeds 11, 23, 37, 53, 71 and 101 through 125. The dashboard uses the first five seeds for comparability with the existing policies. Those rows overlap this study. All variants use the benchmark's original retry-until-deadline setting. The high-level client separately checks predicted retry arrival.

| Variant | Change relative to 2.0 |
|---|---|
| adaptive | Original v1 ranking, feedback and pacing |
| adaptive_v2 | Complete new policy |
| no-probes | Retain late feedback, omit probes |
| deadline-only | Retain v2 ranking with the v1 feedback and pacing rules |
| fixed-ranking | Freeze only the score inputs at 384 kbps, zero delay, jitter and loss, and 200 ms RTO |
| no-decay | Set freshness to one |
| no-fairness | Disable reserved turns |
| v1-ranking | Apply the original score with the extended feedback and pacing rules |

The results separate transport effects from scheduling effects. On the ideal link, the original ranking with extended feedback matched v2. On the moderate link it reached 54.17% utility versus 49.96% for v2, with lower fairness (0.476 versus 0.580). On the dynamic link, removing probes reduced utility to 40.10%, while freezing the ranking estimates raised it to 47.16%. A fixed estimate can outperform a lagging one. The experiment does not isolate each pacing parameter, and the workload uses single-datagram records. Fragment behavior is covered by [queue and session tests](../tests/adaptive.cpp).

## Reproduce

From the repository root after building the Release targets, run

```bash
python3 benchmarks/run.py --binary build/release/pulse_bench --policies adaptive adaptive_v2 --out build/compare
python3 benchmarks/run.py --binary build/release/pulse_bench --policies adaptive_v2 --ablation no-probes --out build/no-probes
python3 benchmarks/ablation.py
diff benchmarks/results/ablation_summary.csv build/ablation/ablation_summary.csv
diff benchmarks/results/ablation_runs.csv build/ablation/ablation_runs.csv
```

The full release verification also replays the [five-seed results](results/adaptive_v2_runs.csv), [summary](results/adaptive_v2_summary.csv) and [feedback](results/adaptive_v2_feedback.csv). Forward byte totals include probes. Probe timeouts count only those observed before the drain ends. Probes still outstanding at that time explain any difference between probes sent and the sum of ACKs and timeouts. Host timing in [profile data](results/adaptive_v2_profile.csv) varies by machine.
