# Verification and delivery

[PulseRoute CI](../.github/workflows/ci.yml) runs on pushes to main, pull requests targeting main and manual dispatch. The Ubuntu 24.04 runner uses Python 3.12, GCC, CMake and Ninja. The workflow has read-only repository access. The standard suite uses simulations and loopback sockets without privileges. A separate main-branch check runs [NetEm](../tests/netem.py) in isolated network and mount namespaces on the disposable GitHub runner. It verifies concurrent IPv4 and IPv6 echo exchanges on separate virtual hosts, delivery, a total blackout and independent feedback on both paths. [Load tests](../benchmarks/STRESS.md) also run five workloads across three NetEm profiles. The separate `PulseRoute-netem-<commit>` artifact contains run and summary CSVs for 14 days. Pull requests skip the privileged step.

## Reproduce a run on WSL 2

Install the Ubuntu build tools in [Requirements.txt](../Requirements.txt). From the repository root, use a dedicated Python environment for the dashboard and CI.

```bash
python3 -m venv .venv
source .venv/bin/activate
python3 -m pip install -r Requirements.txt
python3 -m pip check
bash scripts/verify.sh release
python3 scripts/demo.py
bash scripts/verify.sh sanitizers
bash scripts/package.sh
```

The two build directories are independent. The default compile parallelism is two jobs. To reduce memory use, set `CMAKE_BUILD_PARALLEL_LEVEL=1`. Run the stages in order so packaging uses a tested Release build. Packaging targets Linux x86-64.

| Stage | What must pass |
|---|---|
| Release | 88 CTest cases including [UDP stress tests](../tests/load_checks.py), [UDP batching](../tests/batch.cpp), [network sessions](NETWORK.md#verification), codec, queues, timing, congestion, relay loss, failure recovery and process behavior |
| Dashboard | Eight checks covering data, aggregates, charts, filters, exports and a live six-policy UDP run |
| Replay | 180 scheduling and 80 multipath trials plus the 1,440-run scheduler study reproduce all 11 deterministic CSVs byte for byte. The study reuses the five dashboard seeds |
| UDP demo | Run two live UDP examples and match all 60 simulation rows for the dynamic, outage and lossy-alert scenarios |
| Sanitizers | The same 88 CTest cases with AddressSanitizer, leak detection and UndefinedBehaviorSanitizer |
| Package | Verify the checksum, extract the archive and run the demo, session example, concurrent network clients, sender, receiver and all three benchmark drivers |

A separate CMake project compiles and runs against the installed package. The dashboard test skips its live case when run alone without a benchmark executable. The full release stage builds that executable first. Simulation output goes to `build/release/replay`. Host-dependent resource measurements in `profile.csv` and real UDP timings are excluded from the byte comparison. The dashboard checks the published host measurements against the trial keys.

## Diagnose a failure

- **CTest** shows the failing command output. Run `ctest --test-dir build/release --rerun-failed --output-on-failure` or use `build/sanitizers` to inspect a specific build. Full output is in that build's `Testing/Temporary/LastTest.log`.
- **Replay** prints a unified diff. Compare the first differing scenario, strategy and seed with the [scheduling](../benchmarks/README.md) or [multipath](../benchmarks/MULTIPATH.md) design. Review intended workload or algorithm changes before replacing any published results.
- **Dashboard** can be checked separately with `python3 tests/dashboard_checks.py -v`. Run from the repository root with the virtual environment active.

## Get a verified build

Successful pushes to main upload a commit-specific Linux archive and SHA-256 checksum to the [Actions run](https://github.com/Abhiram8532/PulseRoute/actions/workflows/ci.yml) for 14 days. Pull requests and manual runs exercise packaging without uploading. Follow the [CLI guide](CLI.md) after downloading. The [v1.0 release](https://github.com/Abhiram8532/PulseRoute/releases/tag/v1.0) preserves the original release files separately from short-lived CI artifacts.

## Publish a verified tag

The [release workflow](../.github/workflows/release.yml) runs when a maintainer changes [the release manifest](../.github/release.json) on main. Update the manifest only to publish a release. Provide an existing version tag, its exact commit, the successful main CI run ID for that commit and the SHA-256 digest of the Linux archive. Publish while the CI artifact is available.

The workflow checks the tag and run before packaging the tagged source and release notes. It checks the binary digest before uploading. A manual dispatch on main can retry an interrupted publication. Existing releases are never overwritten.
