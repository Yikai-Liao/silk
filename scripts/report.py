#!/usr/bin/env python3
"""Generate benchmark tables and SVG plots from recorded samples."""

import argparse
import csv
import os
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent.parent
WORKLOADS = {
    1: ("W1 变换归约", "Map/reduce latency", "ns/op", ""),
    2: ("W2 向量内积", "Dot product time", "ms", "GB/s"),
    3: ("W3 重尾分片", "Heavy-tailed scheduling time", "ms", ""),
    4: ("W4 纯 I/O", "Socket ping-pong throughput", "ops/s", "RTT P50 (µs)"),
    5: ("W5 I/O + CPU", "Mixed work throughput", "req/s", "Probe P99 (µs)"),
    6: ("W6 崩溃隔离", "Crash isolation time", "ms", "Survival (%)"),
    7: ("W7 定时器常驻内存", "Resident memory per timer", "Bytes/task", ""),
}
DISPLAY = {
    "silk": "Silk",
    "rayon": "Rayon",
    "tbb": "oneTBB",
    "taskflow": "Taskflow",
    "omp-static": "OpenMP static",
    "omp-guided": "OpenMP guided",
    "go": "Go",
    "tokio": "Tokio",
    "tokio-rayon": "Tokio + Rayon",
    "asio": "Boost.Asio",
    "liburing": "liburing",
    "fork-pipe": "fork + pipe",
}


def legend(ax):
    ax.scatter([], [], marker="|", s=150, color="#23323d", label="P95")
    ax.legend(loc="lower right", frameon=False, fontsize=8)


def plot(rows, path, title, unit, metric, log=False):
    names = [DISPLAY[r["engine"]] for r in rows]
    median = [float(r[f"{metric}_median"]) for r in rows]
    p95 = [float(r[f"{metric}_p95"]) for r in rows]
    colors = ["#0c7971" if r["engine"] == "silk" else "#839aaf" for r in rows]
    fig, ax = plt.subplots(figsize=(8.2, 0.40 * len(rows) + 1.3), layout="constrained")
    ax.barh(names, median, color=colors, height=.56, zorder=2)
    ax.scatter(p95, names, marker="|", s=150, color="#23323d", zorder=3)
    ax.invert_yaxis()
    if log:
        ax.set_xscale("log")
    ax.set_xlabel(unit)
    ax.set_title(title, loc="left", fontweight="bold")
    ax.grid(axis="x", linewidth=.6, alpha=.35, zorder=0)
    for spine in ax.spines.values():
        spine.set_visible(False)
    ax.tick_params(length=0, pad=6)
    legend(ax)
    fig.savefig(path, metadata={"Date": None})
    plt.close(fig)


def format_pair(row, key):
    return f'{float(row[f"{key}_median"]):,.3f} / {float(row[f"{key}_p95"]):,.3f}'


def observations(data):
    indexed = {(int(row["workload"]), row["engine"]): row for row in data}

    def number(workload, engine="silk", metric="primary_median", digits=2):
        return f"{float(indexed[workload, engine][metric]):,.{digits}f}"

    def best(workload, metric="primary_median", descending=False):
        candidates = [row for row in data if int(row["workload"]) == workload]
        row = sorted(candidates, key=lambda item: float(item[metric]), reverse=descending)[0]
        return DISPLAY[row["engine"]], f"{float(row[metric]):,.2f}"

    paragraphs = []
    if all((w, "silk") in indexed for w in (1, 2, 3)):
        dot_engine, dot_time = best(2)
        tail_engine, tail_time = best(3)
        paragraphs.append(
            f"W1 的 Silk 显式 SIMD 路径中位数为 **{number(1, digits=1)} ns/op**。"
            f"W2 为 **{number(2)} ms**、**{number(2, metric='secondary_median')} GB/s**，"
            f"该组最快中位数为 {dot_engine} 的 **{dot_time} ms**。"
            f"W3 的 Silk 重尾调度为 **{number(3)} ms**，该组最快中位数为 {tail_engine} 的 **{tail_time} ms**。"
        )
    if all((w, "silk") in indexed for w in (4, 5)):
        pure_engine, pure_rate = best(4, descending=True)
        mixed_engine, mixed_rate = best(5, descending=True)
        probe_engine, probe_latency = best(5, "secondary_median")
        paragraphs.append(
            f"W4 的 Silk 中位吞吐为 **{number(4, digits=0)} ops/s**，"
            f"该组最高值为 {pure_engine} 的 **{pure_rate} ops/s**。"
            f"W5 的 Silk 中位吞吐为 **{number(5, digits=0)} req/s**，"
            f"探针 P99 中位数为 **{number(5, metric='secondary_median', digits=0)} µs**。"
            f"{mixed_engine} 的吞吐中位数为 **{mixed_rate} req/s**，"
            f"{probe_engine} 的探针 P99 中位数为 **{probe_latency} µs**，在该组最低。"
        )
    if all(key in indexed for key in ((6, "silk"), (6, "fork-pipe"), (7, "silk"), (7, "tokio"), (7, "go"))):
        count = indexed[6, "silk"]["checksum_min"]
        paragraphs.append(
            f"W6 的 Silk 和 fork + pipe 均完成 **{count}/256** 个分片。"
            f"Silk 的中位数为 **{number(6)} ms**，对照为 **{number(6, 'fork-pipe')} ms**。"
            f"耗时 P95 分别为 **{number(6, metric='primary_p95')} ms**"
            f"与 **{number(6, 'fork-pipe', 'primary_p95')} ms**。"
            f"W7 中 Silk 的进程 RSS 净增量为 **{number(7, digits=1)} Bytes/task**，"
            f"Tokio 为 **{number(7, 'tokio', digits=1)}**，Go 为 **{number(7, 'go', digits=1)}**。"
        )
    return "\n\n".join(paragraphs)


def produce(directory, markdown):
    with (directory / "summary.csv").open() as table:
        data = list(csv.DictReader(table))
    figures = directory / "charts"
    figures.mkdir(exist_ok=True)
    relative_figures = Path(os.path.relpath(figures, markdown.parent)).as_posix()
    sections = []
    for workload, (heading, title, unit, secondary) in WORKLOADS.items():
        rows = [row for row in data if int(row["workload"]) == workload]
        if not rows:
            continue
        plot(rows, figures / f"w{workload}.svg", title, unit, "primary", log=workload in (1, 4, 7))
        rel = f"{relative_figures}/w{workload}.svg"
        sections.extend(["", f"## {heading}", "", f"![{title}]({rel})", ""])
        if workload == 5:
            plot(rows, figures / "w5-probes.svg", "I/O probe latency during mixed work",
                 "P99 RTT (µs)", "secondary", log=True)
            sections += [f"![Probe latency]({relative_figures}/w5-probes.svg)", ""]
        columns = f"| 框架 | 样本数 | {unit} Median / P95 |"
        separators = "|---|---:|---:|"
        if secondary:
            columns += f" {secondary} Median / P95 |"
            separators += "---:|"
        sections += [columns, separators]
        for row in rows:
            line = f'| {DISPLAY[row["engine"]]} | {row["n"]} | {format_pair(row, "primary")} |'
            if secondary:
                line += f" {format_pair(row, 'secondary')} |"
            sections.append(line)
    introduction = (ROOT / "docs" / "report-intro.md").read_text().rstrip()
    introduction = introduction.replace("<!-- MEASURED_OBSERVATIONS -->", observations(data))
    markdown.write_text(introduction + "\n" + "\n".join(sections) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--results", type=Path, default=ROOT / "artifacts" / "benchmarks")
    parser.add_argument("--output", type=Path, default=ROOT / "docs" / "report.md")
    args = parser.parse_args()
    produce(args.results, args.output)
