#!/usr/bin/env python3
"""Generate Day 10 benchmark charts for ShardedLRUCache and concurrency deep-dives."""

from pathlib import Path
import matplotlib.pyplot as plt
import numpy as np


OUT_DIR = Path("bench/results")
OUT_DIR.mkdir(parents=True, exist_ok=True)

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
COLOR_GRAY = "#718096"


def plot_exp1_scaling() -> None:
    threads = [1, 2, 4, 8]
    qps_1 = [1017779 / 1e6, 571785 / 1e6, 372496 / 1e6, 668625 / 1e6]
    qps_32 = [1052171 / 1e6, 988911 / 1e6, 1339253 / 1e6, 2775934 / 1e6]
    ratios = [b / a for a, b in zip(qps_1, qps_32)]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11.5, 4.6))

    # Left: QPS Scaling Curve
    ax1.plot(threads, qps_1, marker="o", linewidth=2.2, color=COLOR_RED, label="1-Shard (Global Mutex)")
    ax1.plot(threads, qps_32, marker="s", linewidth=2.2, color=COLOR_BLUE, label="32-Shard (Sharded Mutex)")

    for x, y1, y32 in zip(threads, qps_1, qps_32):
        ax1.annotate(f"{y1:.2f}M", (x, y1), textcoords="offset points", xytext=(0, -15),
                     ha="center", fontsize=8.5, color=COLOR_RED, fontweight="bold")
        ax1.annotate(f"{y32:.2f}M", (x, y32), textcoords="offset points", xytext=(0, 8),
                     ha="center", fontsize=8.5, color=COLOR_BLUE, fontweight="bold")

    ax1.set_xticks(threads)
    ax1.set_ylim(0, 3.25)
    ax1.set_xlabel("Worker Threads (4 vCPU KVM)")
    ax1.set_ylabel("Throughput (Million ops/s)")
    ax1.set_title("1-Shard vs 32-Shard Throughput (80% GET / 20% SET)")
    ax1.legend(loc="upper left", frameon=True)

    # Right: Speedup Ratio (32-Shard / 1-Shard)
    x_pos = np.arange(len(threads))
    bars = ax2.bar(x_pos, ratios, width=0.52, color=COLOR_GREEN, alpha=0.88)
    ax2.axhline(1.0, color=COLOR_GRAY, linestyle=":", linewidth=1.2)
    for bar, r in zip(bars, ratios):
        ax2.text(bar.get_x() + bar.get_width() / 2, r + 0.08, f"{r:.2f}x",
                 ha="center", va="bottom", fontsize=9.5, fontweight="bold", color=COLOR_GREEN)

    ax2.set_xticks(x_pos)
    ax2.set_xticklabels([f"{t}T" for t in threads])
    ax2.set_ylim(0, 4.9)
    ax2.set_xlabel("Concurrency Level")
    ax2.set_ylabel("Throughput Gain (32-Shard / 1-Shard)")
    ax2.set_title("Sharding Speedup Ratio (100k Keys, 4M Ops)")

    fig.suptitle("Exp 1: ShardedLRUCache Multi-Thread Scaling", fontsize=12.5, fontweight="bold")
    fig.tight_layout()
    fig.savefig(OUT_DIR / "day10_exp1_scaling.png", bbox_inches="tight")
    plt.close(fig)


def plot_exp2_false_sharing() -> None:
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11.5, 4.6))

    # Left: Exp 2a Pure Counter + Mutex (0 logical contention)
    labels_a = ["4 Threads\n(1:1 vCPU)", "8 Threads\n(Oversubscribed)"]
    unaligned_a = [130.39, 163.68]  # M ops/s
    aligned_a = [298.60, 249.29]    # M ops/s

    x = np.arange(len(labels_a))
    w = 0.34
    b1 = ax1.bar(x - w / 2, unaligned_a, w, label="Unaligned (48B, shares 64B line)", color=COLOR_RED, alpha=0.88)
    b2 = ax1.bar(x + w / 2, aligned_a, w, label="alignas(64) (64B, isolated line)", color=COLOR_BLUE, alpha=0.88)

    for bar in b1:
        h = bar.get_height()
        ax1.text(bar.get_x() + bar.get_width() / 2, h + 5, f"{h:.1f}M", ha="center", va="bottom", fontsize=8.5)
    for idx, bar in enumerate(b2):
        h = bar.get_height()
        gain = aligned_a[idx] / unaligned_a[idx]
        ax1.text(bar.get_x() + bar.get_width() / 2, h + 5, f"{h:.1f}M\n({gain:.2f}x)",
                 ha="center", va="bottom", fontsize=8.5, fontweight="bold", color=COLOR_BLUE)

    ax1.set_xticks(x)
    ax1.set_xticklabels(labels_a)
    ax1.set_ylim(0, 360)
    ax1.set_ylabel("Throughput (Million ops/s)")
    ax1.set_title("Exp 2a: Pure Mutex+Counter (Zero Logical Contention)")
    ax1.legend(loc="upper right", fontsize=8.5)

    # Right: Exp 2b Real Contiguous LRUCache Shards (sizeof=128B)
    labels_b = ["4 Threads", "8 Threads"]
    unaligned_b = [42.25, 54.14]  # M ops/s
    aligned_b = [34.82, 53.61]    # M ops/s

    b3 = ax2.bar(x - w / 2, unaligned_b, w, label="Unaligned (128B, alignof=8)", color=COLOR_ORANGE, alpha=0.85)
    b4 = ax2.bar(x + w / 2, aligned_b, w, label="alignas(64) (128B, alignof=64)", color=COLOR_GREEN, alpha=0.85)

    for bar in b3:
        h = bar.get_height()
        ax2.text(bar.get_x() + bar.get_width() / 2, h + 1.2, f"{h:.1f}M", ha="center", va="bottom", fontsize=8.5)
    for bar in b4:
        h = bar.get_height()
        ax2.text(bar.get_x() + bar.get_width() / 2, h + 1.2, f"{h:.1f}M", ha="center", va="bottom", fontsize=8.5)

    ax2.set_xticks(x)
    ax2.set_xticklabels(labels_b)
    ax2.set_ylim(0, 68)
    ax2.set_ylabel("Throughput (Million ops/s)")
    ax2.set_title("Exp 2b: Real LRUCache Shard (sizeof=128B, 0B Overhead)")
    ax2.legend(loc="upper left", fontsize=8.5)

    fig.suptitle("Exp 2: False Sharing Effect (Micro-Kernel vs Real Shard Layout)", fontsize=12.5, fontweight="bold")
    fig.tight_layout()
    fig.savefig(OUT_DIR / "day10_exp2_false_sharing.png", bbox_inches="tight")
    plt.close(fig)


def plot_exp3_lock_contention() -> None:
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11.5, 4.6))

    # Left: Context Switches (perf stat & /usr/bin/time -v)
    metrics = ["Voluntary CS\n(/usr/bin/time)", "Involuntary CS\n(/usr/bin/time)", "Total CS\n(perf stat)"]
    shard_1 = [901583 / 1e3, 228717 / 1e3, 1039498 / 1e3]  # thousands
    shard_32 = [66664 / 1e3, 25209 / 1e3, 78770 / 1e3]     # thousands

    x = np.arange(len(metrics))
    w = 0.34
    b1 = ax1.bar(x - w / 2, shard_1, w, label="1-Shard (8T, 4M ops)", color=COLOR_RED, alpha=0.88)
    b2 = ax1.bar(x + w / 2, shard_32, w, label="32-Shard (8T, 4M ops)", color=COLOR_BLUE, alpha=0.88)

    for bar in b1:
        h = bar.get_height()
        ax1.text(bar.get_x() + bar.get_width() / 2, h + 18, f"{h:.1f}k", ha="center", va="bottom", fontsize=8.5)
    for idx, bar in enumerate(b2):
        h = bar.get_height()
        drop = shard_1[idx] / shard_32[idx]
        ax1.text(bar.get_x() + bar.get_width() / 2, h + 18, f"{h:.1f}k\n(-{drop:.1f}x)",
                 ha="center", va="bottom", fontsize=8.5, fontweight="bold", color=COLOR_BLUE)

    ax1.set_xticks(x)
    ax1.set_xticklabels(metrics)
    ax1.set_ylim(0, 1220)
    ax1.set_ylabel("Context Switches (Thousands)")
    ax1.set_title("Context Switches under Contention (futex Sleep/Wake)")
    ax1.legend(loc="upper left", fontsize=8.5)

    # Right: User Time vs System Time stacked bar (/usr/bin/time -v)
    configs = ["1-Shard\n(0.68M QPS)", "32-Shard\n(2.70M QPS)"]
    user_sec = [6.63, 2.79]
    sys_sec = [7.36, 1.49]

    x2 = np.arange(len(configs))
    p1 = ax2.bar(x2, user_sec, width=0.45, label="User CPU Time (s)", color=COLOR_BLUE, alpha=0.88)
    p2 = ax2.bar(x2, sys_sec, width=0.45, bottom=user_sec, label="System CPU Time (s, futex)", color=COLOR_RED, alpha=0.88)

    for i, (u, s) in enumerate(zip(user_sec, sys_sec)):
        sys_pct = s / (u + s) * 100.0
        ax2.text(i, u / 2, f"User\n{u:.2f}s", ha="center", va="center", color="white", fontweight="bold", fontsize=9)
        ax2.text(i, u + s / 2, f"Sys\n{s:.2f}s\n({sys_pct:.1f}%)", ha="center", va="center",
                 color="white", fontweight="bold", fontsize=8.5)
        ax2.text(i, u + s + 0.3, f"Total CPU: {u + s:.2f}s", ha="center", va="bottom", fontsize=9, fontweight="bold")

    ax2.set_xticks(x2)
    ax2.set_xticklabels(configs)
    ax2.set_ylim(0, 16.5)
    ax2.set_ylabel("CPU Time (Seconds, sum across cores)")
    ax2.set_title("User vs Kernel CPU Time Breakdown")
    ax2.legend(loc="upper right", fontsize=8.5)

    fig.suptitle("Exp 3: Lock Contention & Kernel futex Overhead (8 Threads, 4M Ops)", fontsize=12.5, fontweight="bold")
    fig.tight_layout()
    fig.savefig(OUT_DIR / "day10_exp3_lock_contention.png", bbox_inches="tight")
    plt.close(fig)


def plot_exp4_cache_locality() -> None:
    tiers = ["L2 Tier\n2k keys (~0.3 MB)", "L3 Tier\n50k keys (~8.0 MB)", "RAM Tier\n1M keys (~160.9 MB)"]
    qps = [16.06, 4.65, 1.81]       # Million ops/s
    ns_per_op = [62.3, 215.1, 552.0]  # Effective system ns/op

    fig, ax1 = plt.subplots(figsize=(8.2, 4.8))
    x = np.arange(len(tiers))

    bars = ax1.bar(x, qps, width=0.48, color=[COLOR_GREEN, COLOR_BLUE, COLOR_RED], alpha=0.85, label="Total QPS (M ops/s)")
    for i, (bar, val) in enumerate(zip(bars, qps)):
        note = "" if i == 0 else f"\n(-{qps[0] / val:.2f}x)"
        ax1.text(bar.get_x() + bar.get_width() / 2, val + 0.35, f"{val:.2f}M{note}",
                 ha="center", va="bottom", fontsize=9, fontweight="bold")

    ax1.set_xticks(x)
    ax1.set_xticklabels(tiers)
    ax1.set_ylim(0, 19.5)
    ax1.set_ylabel("Total Throughput (Million ops/s)", color=COLOR_BLUE, fontweight="bold")
    ax1.tick_params(axis="y", labelcolor=COLOR_BLUE)

    ax2 = ax1.twinx()
    ax2.spines["top"].set_visible(False)
    ax2.grid(False)
    ax2.plot(x, ns_per_op, color=COLOR_ORANGE, marker="D", linewidth=2.4, markersize=7, label="Avg Cost (ns/op)")
    for i, lat in enumerate(ns_per_op):
        offset_y = 14 if i < 2 else -18
        ax2.annotate(f"{lat:.1f} ns/op", (x[i], lat), textcoords="offset points", xytext=(0, offset_y),
                     ha="center", fontsize=9, fontweight="bold", color=COLOR_ORANGE)

    ax2.set_ylim(0, 650)
    ax2.set_ylabel("System Avg Latency (ns/op)", color=COLOR_ORANGE, fontweight="bold")
    ax2.tick_params(axis="y", labelcolor=COLOR_ORANGE)

    lines1, labels1 = ax1.get_legend_handles_labels()
    lines2, labels2 = ax2.get_legend_handles_labels()
    ax1.legend(lines1 + lines2, labels1 + labels2, loc="upper center", frameon=True)

    plt.title("Exp 4: Working Set Size vs Cache Locality (32-Shard, 8 Threads, 100% GET)",
              fontsize=11.5, fontweight="bold", pad=12)
    fig.tight_layout()
    fig.savefig(OUT_DIR / "day10_exp4_cache_locality.png", bbox_inches="tight")
    plt.close(fig)


def main() -> None:
    plot_exp1_scaling()
    plot_exp2_false_sharing()
    plot_exp3_lock_contention()
    plot_exp4_cache_locality()
    print(f"Generated 4 charts in {OUT_DIR.resolve()}:")
    for p in sorted(OUT_DIR.glob("day10_*.png")):
        print(f"  - {p}")


if __name__ == "__main__":
    main()