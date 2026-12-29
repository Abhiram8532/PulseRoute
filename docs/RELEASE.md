# PulseRoute v2.0

PulseRoute 2.0 adds two-way IPv4 and IPv6 sessions, live UDP telemetry, optional WireGuard enforcement and predictive two-path routing. The Linux package includes the client, echo server and load driver. The source package includes the C++20 library, Streamlit dashboard, tests and reproducible studies.

## Highlights

- Run `python3 scripts/demo.py` from source to see queue replacement, retry recovery, simulation replay and overload handling.
- Select **Load tests** in the dashboard to compare recorded latency and live traffic. Use `benchmarks/stress.py` for larger runs.
- Use `pulse::Node` for concurrent sessions, bounded reassembly, automatic reconnection, batched UDP and path failover. The network tools now use early loss recovery after three later acknowledgments.
- Set `PULSE_WIREGUARD` on both network tools to require a configured kernel WireGuard device. Ordinary UDP remains plaintext. Run it only on trusted networks.
- Try predictive routing with `benchmarks/paths.py --predictive`. Forecasting helped some scenarios and hurt others. It remains opt-in.

## Upgrade

Rebuild C++ consumers against the new headers and library. Use `find_package(PulseRoute 2.0 CONFIG REQUIRED)`. The base PRTE frame and existing loopback envelope are unchanged. Both ends of a network session must speak the PN envelope. The original four routing modes remain the default benchmark matrix.

## Downloads

Use the Linux x86-64 archive on Ubuntu 24.04 or a compatible WSL 2 installation. Verify the two named archives with `sha256sum -c SHA256SUMS`. The Python environment in Requirements.txt is needed only for the dashboard and its checks.

[Technical report](https://github.com/Abhiram8532/PulseRoute/blob/v2.0/docs/PulseRoute-v2.0-Report.pdf) · [Security](https://github.com/Abhiram8532/PulseRoute/blob/v2.0/docs/SECURITY.md) · [Test methods](https://github.com/Abhiram8532/PulseRoute/blob/v2.0/docs/VERIFICATION.md)
