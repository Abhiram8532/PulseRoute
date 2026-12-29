"""Real UDP observations, kept separate from simulation results."""
import csv
import os
from pathlib import Path
import selectors
import subprocess
import sys
import time

import pandas as pd
import plotly.graph_objects as go
import streamlit as st

import plots
from trials import SOURCE, csv_bytes

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "benchmarks"))
import stress

LABELS = {"steady": "Steady", "concurrent": "16 sessions", "fragment": "4 KiB fragments",
          "fanout": "64 sessions", "overload": "Overload", "soak": "60-second run"}
FIELDS = ["Elapsed (ms)", "Offered", "Accepted", "Echoed", "On time", "Mean RTT (ms)", "Retries"]


def load():
    short = pd.read_csv(SOURCE / "stress_runs.csv")
    long = pd.read_csv(SOURCE / "soak/stress_runs.csv").assign(case="soak")
    rows = pd.concat([short, long], ignore_index=True)
    if (set(rows.case) != set(LABELS) or rows.duplicated(["case", "run"]).any()
            or not rows.planned.eq(rows.skipped + rows.full + rows.missing + rows.echoed).all()
            or not rows.echoed.ge(rows.timely).all()):
        raise ValueError("Inconsistent workload records")
    return rows


def breakdown(rows):
    fig = go.Figure()
    for title, series, color in [
        ("On time", rows.timely, plots.MINT),
        ("Late", rows.echoed - rows.timely, plots.GOLD),
        ("Queue full", rows.full, "#f58c95"),
        ("Missing", rows.missing, plots.LILAC),
        ("Skipped", rows.skipped, plots.BLUE),
    ]:
        fig.add_bar(name=title, x=[f"Run {i}" for i in rows.run],
                    y=series.tolist(), marker_color=color)
    return plots.style(fig, 265).update_layout(barmode="stack", bargap=.52)


def stream(folder, case):
    # Only the bundled executables, fixed presets and IPv4 loopback are allowed.
    with stress.server(folder / "pulse_node", "127.0.0.1") as (host, port):
        command = [folder / "pulse_load", host, str(port), *map(str, stress.CASES[case]),
                   "5000", "200", "2500"]
        proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, env={**os.environ, "PULSE_TELEMETRY": "1"})
        try:
            with selectors.DefaultSelector() as ready:
                ready.register(proc.stderr, selectors.EVENT_READ)
                until = time.monotonic() + 22
                while True:
                    if not ready.select(max(0, until - time.monotonic())):
                        raise TimeoutError("Load client timed out")
                    line = proc.stderr.readline()
                    if not line:
                        break
                    if not line.startswith("sample,"):
                        raise ValueError(line.strip())
                    yield dict(zip(FIELDS, map(float, line.split(",")[1:]), strict=True))
            if proc.wait(timeout=2):
                raise ValueError("Load client failed")
            record, = csv.DictReader(proc.stdout)
            yield stress.parse_record(record)
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            proc.stderr.close()
            proc.stdout.close()


def live(chart, heading):
    folder = ROOT / "build/release"
    heading("Live UDP telemetry", "Five seconds on this server’s IPv4 loopback · samples every ~250 ms")
    if not all(os.access(folder / name, os.X_OK) for name in ("pulse_load", "pulse_node")):
        st.info("Build pulse_load and pulse_node in build/release to enable the live check.")
        return
    case = st.selectbox("Local workload", list(stress.CASES), format_func=LABELS.get)
    if st.button("Run live test", type="primary", icon=":material/play_arrow:"):
        samples = []
        st.session_state.pop("udp_result", None)
        panel = st.empty()
        try:
            for row in stream(folder, case):
                if "planned" in row:
                    st.session_state.udp_result = (case, samples, row)
                    break
                samples.append(row)
                panel.line_chart(pd.DataFrame(samples), x=FIELDS[0], y=["Accepted", "Echoed", "On time"],
                                 height=240)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            st.error(f"UDP test stopped. {exc}")
        finally:
            panel.empty()
    if "udp_result" in st.session_state:
        name, samples, row = st.session_state.udp_result
        st.write(f"**{LABELS[name]}** · {row['echoed']:,} of {row['planned']:,} echoed · "
                 f"{row['timely']:,} on time · {row['retry_packets']} client retries")
        if samples:
            frame = pd.DataFrame(samples)
            left, right = st.columns(2)
            left.line_chart(frame, x=FIELDS[0], y=["Offered", "Echoed", "On time"], height=225)
            right.line_chart(frame, x=FIELDS[0], y="Mean RTT (ms)", height=225)
            st.download_button("Export live samples", csv_bytes(frame), "telemetry.csv", "text/csv")
        st.dataframe(pd.DataFrame([row]), hide_index=True)


def render(chart, heading):
    st.html('<div class="labhead"><h1>UDP load tests</h1><div class="hints">'
            '<span class="tag">Recorded loopback</span>Linux · two processes · 200 ms deadline</div></div>')
    try:
        rows = load()
        comparison = pd.read_csv(SOURCE / "performance_summary.csv")
    except (OSError, KeyError, ValueError) as exc:
        st.error(f"Cannot load measurements. {exc}")
        return
    case = st.selectbox("Recorded workload", list(LABELS), format_func=LABELS.get,
                        index=1, key="load_case")
    chosen = rows[rows.case == case]
    totals = chosen.sum(numeric_only=True)
    stats = [("Echoed / planned", f"{totals.echoed:,.0f} / {totals.planned:,.0f}"),
             ("On time", f"{totals.timely / totals.planned:.2%}"),
             ("Median goodput", f"{chosen.goodput_mbps.median():.3f} Mbps"),
             ("Client retries", f"{totals.retry_packets:,.0f}")]
    st.html('<div class="tiles load-stats">' + ''.join(
        f'<section class="tile"><div class="label">{k}</div><strong>{v}</strong></section>'
        for k, v in stats) + '</div>')
    a, b = st.columns(2)
    with a, st.container(border=True):
        heading("Request outcomes", "Counts include missed send slots and admission failures")
        chart(breakdown(chosen))
    with b, st.container(border=True):
        heading("Round-trip latency", "Milliseconds per echoed message · lower is better")
        fig = go.Figure()
        for q, color in zip(("p50", "p95", "p99"), (plots.BLUE, plots.LILAC, plots.GOLD)):
            fig.add_bar(name=q.upper(), x=[f"Run {i}" for i in chosen.run],
                        y=chosen[q + "_ms"].tolist(), marker_color=color)
        chart(plots.style(fig, 265))
    with st.expander("Individual measurements"):
        st.dataframe(chosen, hide_index=True)
        st.download_button("Export measurements", csv_bytes(chosen), f"{case}.csv", "text/csv")
    with st.container(border=True):
        live(chart, heading)
    with st.container(border=True):
        heading("C++ optimization study", "Separate microbenchmarks · 12 pairs per workload · median rates")
        pivot = comparison.pivot(index="case", columns="version", values="operations_per_s")
        pivot["Speedup"] = pivot.after / pivot.before
        st.dataframe(pivot[["before", "after", "Speedup"]].rename(
            columns={"before": "Baseline ops/s", "after": "Optimized ops/s"}).round(2),
            width="stretch")
        st.download_button("Export all comparisons", csv_bytes(comparison), "comparison.csv", "text/csv")
