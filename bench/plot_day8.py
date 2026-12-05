import csv
from pathlib import Path
import matplotlib.pyplot as plt

RESULTS = Path("bench/results")


def load_kv(path: Path) -> dict[str, float]:
    data = {}
    with path.open() as f:
        for row in csv.DictReader(f):
            data[row["metric"]] = float(row["value"])
    return data


def plot_rehash_spikes():
    xs, no_res, with_res = [], [], []
    with (RESULTS / "rehash_spikes.csv").open() as f:
        for row in csv.DictReader(f):
            xs.append(int(row["op_index"]) / 1e5)  # 100k units
            no_res.append(float(row["no_reserve_max_ns"]) / 1e3)      # us
            with_res.append(float(row["with_reserve_max_ns"]) / 1e3)  # us

    plt.figure(figsize=(10, 4.5), dpi=150)
    plt.plot(xs, no_res, color="#d62728", alpha=0.85, linewidth=1.1, label="Without reserve()")
    plt.plot(xs, with_res, color="#1f77b4", alpha=0.85, linewidth=1.1, label="With reserve(capacity)")
    plt.yscale("log")
    plt.xlabel("Insertions (x 100,000)")
    plt.ylabel("Max Latency per 1k Ops (us, log scale)")
    plt.title("1M LRUCache::set() Rehash Tail Latency Spikes")
    plt.grid(True, which="both", linestyle="--", alpha=0.35)
    plt.legend()
    plt.tight_layout()
    plt.savefig(RESULTS / "rehash_spikes.png")
    plt.close()


def plot_rehash_percentiles():
    labels, no_res, with_res = [], [], []
    with (RESULTS / "rehash_percentiles.csv").open() as f:
        for row in csv.DictReader(f):
            labels.append(row["percentile"])
            no_res.append(float(row["no_reserve_ns"]) / 1e3)      # us
            with_res.append(float(row["with_reserve_ns"]) / 1e3)  # us

    x = list(range(len(labels)))
    w = 0.36
    plt.figure(figsize=(8.5, 4.5), dpi=150)
    b1 = plt.bar([i - w / 2 for i in x], no_res, width=w, color="#d62728", label="Without reserve()")
    b2 = plt.bar([i + w / 2 for i in x], with_res, width=w, color="#1f77b4", label="With reserve(capacity)")
    plt.yscale("log")
    plt.xticks(x, labels)
    plt.ylabel("Latency (us, log scale)")
    plt.title("1M LRUCache::set() Latency Percentiles")
    plt.grid(True, axis="y", which="both", linestyle="--", alpha=0.35)
    for bars in (b1, b2):
        for bar in bars:
            h = bar.get_height()
            plt.text(bar.get_x() + bar.get_width() / 2, h * 1.12, f"{h:.2f}",
                     ha="center", va="bottom", fontsize=8)
    plt.legend()
    plt.tight_layout()
    plt.savefig(RESULTS / "rehash_percentiles.png")
    plt.close()


def plot_memory_and_clock():
    s = load_kv(RESULTS / "summary.csv")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.5, 4.2), dpi=150)

    # 左图：内存放大对比
    m_labels = ["Payload\n(16B+16B)", "15B+15B\n(SSO)", "16B+16B\n(Heap)"]
    m_vals = [32.0, s["mem_bytes_per_entry_15B_SSO"], s["mem_bytes_per_entry_16B_Heap"]]
    colors = ["#2ca02c", "#ff7f0e", "#d62728"]
    bars = ax1.bar(m_labels, m_vals, color=colors, width=0.52)
    ax1.set_ylabel("Bytes per Entry (VmRSS)")
    ax1.set_title("Real Memory Overhead per Entry (1M Entries)")
    ax1.grid(True, axis="y", linestyle="--", alpha=0.35)
    for bar, v in zip(bars, m_vals):
        ax1.text(bar.get_x() + bar.get_width() / 2, v + 5, f"{v:.1f} B",
                 ha="center", va="bottom", fontsize=9)

    # 右图：时钟开销占比
    c_labels = ["steady_clock::now()\n(vDSO)", "LRUCache::get()\n(100k keys)"]
    c_vals = [s["clock_now_ns"], s["lru_get_ns"]]
    bars2 = ax2.bar(c_labels, c_vals, color=["#9467bd", "#1f77b4"], width=0.45)
    ax2.set_ylabel("Average Latency (ns)")
    ax2.set_title(f"Clock Cost vs get() ({s['clock_ratio_pct']:.1f}% share)")
    ax2.grid(True, axis="y", linestyle="--", alpha=0.35)
    for bar, v in zip(bars2, c_vals):
        ax2.text(bar.get_x() + bar.get_width() / 2, v + 3, f"{v:.1f} ns",
                 ha="center", va="bottom", fontsize=9)

    plt.tight_layout()
    plt.savefig(RESULTS / "memory_and_clock.png")
    plt.close()


if __name__ == "__main__":
    plot_rehash_spikes()
    plot_rehash_percentiles()
    plot_memory_and_clock()
    print("Charts saved to bench/results/*.png")