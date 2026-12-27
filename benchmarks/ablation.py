"""Compare scheduling and feedback changes on identical simulated workloads."""
import argparse
from pathlib import Path
from statistics import mean, stdev
from types import SimpleNamespace

from run import ABLATIONS, ALL_POLICIES, PROFILES, trial, write

SEEDS = [11, 23, 37, 53, 71, *range(101, 126)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("build/release/pulse_bench"))
    parser.add_argument("--out", type=Path, default=Path("build/ablation"))
    args = parser.parse_args()
    rows, summary = [], []
    for scenario, phases in PROFILES.items():
        baseline = {}
        for variant in ["adaptive", "adaptive_v2", *ABLATIONS]:
            policy = "adaptive" if variant == "adaptive" else "adaptive_v2"
            options = SimpleNamespace(binary=args.binary, mode="sim", duration_ms=5000,
                                      ablation=variant if variant in ABLATIONS else None)
            scores, deltas, samples = [], [], []
            for seed in SEEDS:
                result = trial(options, phases, seed, ALL_POLICIES.index(policy))
                score = 100 * int(result["earned_utility"]) / int(result["offered_utility"])
                scores.append(score)
                samples.append(int(result["rtt_samples"]))
                if variant == "adaptive":
                    baseline[seed] = score
                deltas.append(score - baseline[seed])
                rows.append(dict(scenario=scenario, variant=variant, seed=seed,
                                 **{k: result.get(k, 0) for k in (
                                     "earned_utility", "offered_utility", "dsr", "jain_dsr",
                                     "rtt_samples", "late_samples", "probes_sent", "probe_acks",
                                     "tx_bytes", "retry_bytes", "p95_ms")}))
            summary.append(dict(scenario=scenario, variant=variant, trials=len(scores),
                                utility_pct=f"{mean(scores):.6f}",
                                delta_vs_v1_pp=f"{mean(deltas):.6f}",
                                paired_sd_pp=f"{stdev(deltas):.6f}",
                                wins_vs_v1=sum(d > 0 for d in deltas),
                                ties_vs_v1=deltas.count(0),
                                zero_rtt_trials=samples.count(0)))
        print(scenario, "complete", flush=True)
    args.out.mkdir(exist_ok=True, parents=True)
    write(args.out / "ablation_runs.csv", rows)
    write(args.out / "ablation_summary.csv", summary)


if __name__ == "__main__":
    main()
