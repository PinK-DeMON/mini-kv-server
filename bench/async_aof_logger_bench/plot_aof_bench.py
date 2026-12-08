#!/usr/bin/env python3
"""Plot Day 11 AsyncAofLogger benchmark results from summary.csv."""

import csv
from pathlib import Path
import matplotlib.pyplot as plt
import numpy as np


OUT_DIR = Path("bench/results/async_aof_logger_bench")
CSV_PATH = OUT_DIR / "summary.csv"

plt.rcParams.update({
    "figure.dpi": 200,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "grid.alpha": 0.25,
    "grid.linestyle": "--",
    "font.size": 10,
})

COLOR_RED = "#D9534F"
COLOR_BLUE = "#2B6CB0"
COLOR_GREEN = "#2F855A"
COLOR_ORANGE = "#DD6B20"


def load_rows() -> dict[str, list[dict[str, float | str]]]:
    groups: dict[str, list[dict[str, float | str]]] = {"exp1": [], "exp2": [], "exp3": []}
    with CSV_PATH.open("r", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            groups[row["exp"]].append({
                "name": row["name"],
                "qps": float(row["qps"]),
                "mb_per_sec": float(row["mb_per_sec"]),
                "avg_us": float(row["avg_us"]),
                "p50_us": float(row["p50_us"]),
                "p99_us": float(row["p99_us"]),
                "p999_us": float(row["p999_us"]),
                "max_us": float(row["max_us"]),
            })
    return groups


def plot_exp1(rows: list[dict[str, float | str]]) -> None:
    names = [str(r["name"]) for r in rows]
    qps = [float(r["qps"]) for r in rows]
    p50 = [max(float(r["p50_us"]), 0.01) for r in rows]
    p99 = [max(float(r["p99_us"]), 0.01) for r in rows]
    p999 = [max(float(r["p999_us"]), 0.01) for r in rows]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11.5, 4.6))

    x = np.arange(len(names))
    colors = [COLOR_RED, COLOR_BLUE, COLOR_GREEN]
    bars = ax1.bar(x, qps, width=0.5, color=colors, alpha=0.88)
    ax1.set_yscale("log")
    for i, (bar, val) in enumerate(zip(bars, qps)):
        ratio = "" if i == 0 else f"\n({val / qps[0]:.0f}x)"
        label = f"{val / 1e6:.2f}M" if val >= 1e6 else (f"{val / 1e3:.1f}k" if val >= 1e3 else f"{val:.0f}")
        ax1.text(bar.get_x() + bar.get_width() / 2, val * 1.18, f"{label}{ratio}",
                 ha="center", va="bottom", fontsize=8.8, fontweight="bold")
    ax1.set_xticks(x)
    ax1.set_xticklabels(names)
    ax1.set_ylim(min(qps) * 0.4, max(qps) * 5.0)
    ax1.set_ylabel("Write Throughput (ops/s, log scale)")
    ax1.set_title("Write Throughput by FsyncPolicy")

    w = 0.25
    b1 = ax2.bar(x - w, p50, w, label="P50", color=COLOR_GREEN, alpha=0.88)
    b2 = ax2.bar(x, p99, w, label="P99", color=COLOR_BLUE, alpha=0.88)
    b3 = ax2.bar(x + w, p999, w, label="P99.9", color=COLOR_ORANGE, alpha=0.88)
    ax2.set_yscale("log")
    for grp in (b1, b2, b3):
        for bar in grp:
            h = bar.get_height()
            ax2.text(bar.get_x() + bar.get_width() / 2, h * 1.15, f"{h:.2f}" if h < 10 else f"{h:.0f}",
                     ha="center", va="bottom", fontsize=7.5)
    ax2.set_xticks(x)
    ax2.set_xticklabels(names)
    ax2.set_ylim(min(p50) * 0.4, max(p999) * 4.5)
    ax2.set_ylabel("Foreground append() Latency (us, log scale)")
    ax2.set_title("Frontend append() Latency Percentiles")
    ax2.legend(loc="upper right")

    fig.suptitle("Exp 1: Synchronous fsync (kAlways) vs Async Double-Buffered AOF", fontsize=12, fontweight="bold")
    fig.tight_layout()
    fig.savefig(OUT_DIR / "policy_comparison.png", bbox_inches="tight")
    plt.close(fig)


def plot_exp2(rows: list[dict[str, float | str]]) -> None:
    names = [str(r["name"]) for r in rows]
    avg_v = [max(float(r["avg_us"]), 0.01) for r in rows]
    p50_v = [max(float(r["p50_us"]), 0.01) for r in rows]
    p99_v = [max(float(r["p99_us"]), 0.01) for r in rows]

    fig, ax = plt.subplots(figsize=(7.6, 4.6))
    x = np.arange(len(names))
    w = 0.24
    b1 = ax.bar(x - w, avg_v, w, label="Avg", color=COLOR_BLUE, alpha=0.88)
    b2 = ax.bar(x, p50_v, w, label="P50", color=COLOR_GREEN, alpha=0.88)
    b3 = ax.bar(x + w, p99_v, w, label="P99", color=COLOR_RED, alpha=0.88)

    ax.set_yscale("log")
    for grp in (b1, b2, b3):
        for bar in grp:
            h = bar.get_height()
            ax.text(bar.get_x() + bar.get_width() / 2, h * 1.15, f"{h:.1f} us",
                    ha="center", va="bottom", fontsize=8.5, fontweight="bold")

    ratio = avg_v[1] / avg_v[0]
    ax.set_xticks(x)
    ax.set_xticklabels(["4KB write()\n(Copy to Page Cache)", f"fsync()\n(Flush to Disk, {ratio:.1f}x slower)"])
    ax.set_ylim(min(p50_v) * 0.4, max(p99_v) * 4.0)
    ax.set_ylabel("Syscall Latency (us, log scale)")
    ax.set_title("Exp 2: 4KB write() vs fsync() Cost")
    ax.legend(loc="upper left")

    fig.tight_layout()
    fig.savefig(OUT_DIR / "write_vs_fsync.png", bbox_inches="tight")
    plt.close(fig)


def plot_exp3(rows: list[dict[str, float | str]]) -> None:
    names = [str(r["name"]) for r in rows]
    qps = [float(r["qps"]) / 1e6 for r in rows]
    p99 = [float(r["p99_us"]) for r in rows]

    fig, ax1 = plt.subplots(figsize=(8.0, 4.6))
    x = np.arange(len(names))

    bars = ax1.bar(x, qps, width=0.45, color=COLOR_BLUE, alpha=0.85, label="Throughput (M ops/s)")
    for bar, v in zip(bars, qps):
        ax1.text(bar.get_x() + bar.get_width() / 2, v + max(qps) * 0.03, f"{v:.2f}M",
                 ha="center", va="bottom", fontsize=9, fontweight="bold", color=COLOR_BLUE)
    ax1.set_xticks(x)
    ax1.set_xticklabels(names)
    ax1.set_ylim(0, max(qps) * 1.25)
    ax1.set_xlabel("Buffer Flush Threshold")
    ax1.set_ylabel("Throughput (Million ops/s)", color=COLOR_BLUE, fontweight="bold")
    ax1.tick_params(axis="y", labelcolor=COLOR_BLUE)

    ax2 = ax1.twinx()
    ax2.spines["top"].set_visible(False)
    ax2.grid(False)
    ax2.plot(x, p99, color=COLOR_ORANGE, marker="D", linewidth=2.2, markersize=7, label="Frontend P99 (us)")
    for xi, lat in zip(x, p99):
        ax2.annotate(f"{lat:.2f} us", (xi, lat), textcoords="offset points", xytext=(0, 10),
                     ha="center", fontsize=8.8, fontweight="bold", color=COLOR_ORANGE)
    ax2.set_ylim(0, max(p99) * 1.35 + 0.1)
    ax2.set_ylabel("Frontend append() P99 Latency (us)", color=COLOR_ORANGE, fontweight="bold")
    ax2.tick_params(axis="y", labelcolor=COLOR_ORANGE)

    l1, lb1 = ax1.get_legend_handles_labels()
    l2, lb2 = ax2.get_legend_handles_labels()
    ax1.legend(l1 + l2, lb1 + lb2, loc="upper left")

    plt.title("Exp 3: Flush Threshold vs Throughput & P99 Latency (kEverySec)", fontsize=11.5, fontweight="bold")
    fig.tight_layout()
    fig.savefig(OUT_DIR / "batch_threshold.png", bbox_inches="tight")
    plt.close(fig)


def main() -> None:
    if not CSV_PATH.exists():
        raise FileNotFoundError(f"{CSV_PATH} not found. Run async_aof_logger_bench first.")
    groups = load_rows()
    plot_exp1(groups["exp1"])
    plot_exp2(groups["exp2"])
    plot_exp3(groups["exp3"])
    print(f"Generated 3 charts in {OUT_DIR.resolve()}:")
    for p in sorted(OUT_DIR.glob("*.png")):
        print(f"  - {p}")


if __name__ == "__main__":
    main()