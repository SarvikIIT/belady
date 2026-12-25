"""plot.py: turns the CSV files in bench/results/ into plots and tables.

Usage: python3 bench/plot.py

hitratio.csv -> hitratio.png
real_traces.csv -> real_traces.png  miss ratios on production traces
latency.csv  -> latency.png       p99.9 against the number of threads
                throughput.png    the same for the throughput
                skipped.png       what version 2 pays for never waiting on inserts
                tables.md         median and range of every configuration; the README quotes it
"""
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd

RESULTS = Path(__file__).parent / "results"
KEY_SPACE = 100_000  # must match run_hitratio.sh
POLICIES = {  # name in the CSV -> label, colour, line style
    "min": ("Belady MIN (offline optimum)", "#7f7f7f", "--"),
    "s3fifo": ("S3-FIFO", "#1f77b4", "-"),
    "lru": ("LRU", "#d62728", "-"),
}
TITLES = {
    "zipf_0.6": "Zipf 0.6", "zipf_0.8": "Zipf 0.8", "zipf_0.99": "Zipf 0.99", "zipf_1.2": "Zipf 1.2",
    "scanmix_0.99": "Zipf 0.99 with scans",
}
REAL_TRACES = {
    "twitter_52": "Twitter, cluster 52", "twitter_45": "Twitter, cluster 45",
    "meta_kv": "Meta, key-value", "meta_cdn": "Meta, CDN", "wikipedia": "Wikipedia, CDN",
    "meta_storage": "Meta, block storage",
}
VARIANTS = {  # name in the CSV -> colour, line style. Same order in every plot and table.
    "lru-mutex": ("#d62728", "-"), "s3-mutex": ("#ff7f0e", "-"), "s3-spin": ("#e377c2", "-"),
    "s3-ticket": ("#8c564b", "-"), "rocksdb-lru": ("#7f7f7f", "--"), "rocksdb-hcc": ("#111111", "--"),
    "v2-block": ("#17becf", "-"), "v2": ("#1f77b4", "-"),
}
WORKLOADS = {"read_heavy": "read-heavy", "miss_heavy": "miss-heavy"}
CONFIGURATION = ["variant", "workload", "threads", "pinned"]


def plot_hit_ratio():
    rows = pd.read_csv(RESULTS / "hitratio.csv")
    figure, axes = plt.subplots(1, len(TITLES), figsize=(17, 3.8), sharey=True)
    for axis, (trace, title) in zip(axes, TITLES.items()):
        for policy, (label, colour, style) in POLICIES.items():
            mine = rows[(rows.trace == trace) & (rows.policy == policy)]
            axis.plot(100 * mine.capacity / KEY_SPACE, 100 * mine.hit_ratio, style, marker=".",
                      color=colour, label=label)
        axis.set_xscale("log")
        axis.set_xticks([0.1, 1, 10], ["0.1%", "1%", "10%"])
        axis.set_title(title)
        axis.set_xlabel("cache size / key space")
        axis.grid(alpha=0.3)
    axes[0].set_ylabel("hit ratio (%)")
    axes[0].set_ylim(0, 100)
    axes[0].legend(loc="upper left", fontsize=8)
    figure.tight_layout()
    figure.savefig(RESULTS / "hitratio.png", dpi=130)


def plot_real_traces():
    rows = pd.read_csv(RESULTS / "real_traces.csv")
    figure, axes = plt.subplots(1, len(REAL_TRACES), figsize=(17, 3.6), sharey=True)
    for axis, (trace, title) in zip(axes, REAL_TRACES.items()):
        for shift, (policy, (label, colour, _)) in enumerate(POLICIES.items(), -1):
            mine = rows[(rows.trace == trace) & (rows.policy == policy)].sort_values("capacity")
            axis.bar([size + 0.27 * shift for size in range(3)], 100 * (1 - mine.hit_ratio),
                     width=0.25, color=colour, label=label)
        axis.set_xticks(range(3), ["0.1%", "1%", "10%"])
        axis.set_title(title)
        axis.set_xlabel("cache size / different keys")
        axis.grid(alpha=0.3, axis="y")
        axis.set_axisbelow(True)
    axes[0].set_ylabel("miss ratio (%), lower is better")
    axes[0].legend(fontsize=8)
    figure.tight_layout()
    figure.savefig(RESULTS / "real_traces.png", dpi=130)


def plot_against_threads(rows, column, scale, label, title, file):
    """Four panels: both workloads, unpinned and pinned. Lines are medians, bands min to max."""
    cpus = cpu_count()
    figure, axes = plt.subplots(2, 2, figsize=(13, 9), sharex=True, sharey=True)
    for row, (workload, workload_label) in zip(axes, WORKLOADS.items()):
        for axis, pinned in zip(row, (0, 1)):
            panel = rows[(rows.workload == workload) & (rows.pinned == pinned)]
            for variant, (colour, style) in VARIANTS.items():
                group = panel[panel.variant == variant].groupby("threads")[column]
                axis.plot(group.median() * scale, style, marker="o", markersize=4, color=colour,
                          label=variant)
                axis.fill_between(group.median().index, group.min() * scale, group.max() * scale,
                                  color=colour, alpha=0.12, linewidth=0)
            axis.axvline(cpus, color="#444444", linewidth=1, linestyle=":")
            axis.text(cpus * 1.05, 0.02, f"{cpus} virtual CPUs", fontsize=8,
                      transform=axis.get_xaxis_transform())
            axis.set_xscale("log", base=2)
            axis.set_yscale("log")
            ticks = sorted(rows.threads.unique())
            axis.set_xticks(ticks, ticks)
            axis.set_title(f"{workload_label}, {'pinned' if pinned else 'not pinned'}")
            axis.grid(alpha=0.3)
        row[0].set_ylabel(label)
    for axis in axes[1]:
        axis.set_xlabel("threads")
    axes[0][0].legend(fontsize=8)
    figure.suptitle(title)
    figure.tight_layout()
    figure.savefig(RESULTS / file, dpi=130)


def plot_skipped(rows):
    """How many inserts v2 skips, and how its hit ratio compares with v2-block, which skips none."""
    figure, (left, right) = plt.subplots(1, 2, figsize=(12, 4.2))
    rows = rows[rows.pinned == 0].assign(skipped=100 * rows.skipped_inserts / rows.misses)
    for (workload, label), colour in zip(WORKLOADS.items(), ("#1f77b4", "#ff7f0e")):
        mine = rows[rows.workload == workload]
        skipped = mine[mine.variant == "v2"].groupby("threads").skipped.median()
        left.plot(skipped, "o-", color=colour, label=label)
        for variant, style in (("v2", "o-"), ("v2-block", "s--")):
            ratio = 100 * mine[mine.variant == variant].groupby("threads").hit_ratio.median()
            right.plot(ratio, style, color=colour, label=f"{label}, {variant}")
    left.set_ylabel("skipped inserts (% of misses)")
    left.set_ylim(0, 100)
    right.set_ylabel("hit ratio (%)")
    right.set_ylim(60, 100)
    for axis in (left, right):
        axis.set_xscale("log", base=2)
        ticks = sorted(rows.threads.unique())
        axis.set_xticks(ticks, ticks)
        axis.set_xlabel("threads (not pinned)")
        axis.grid(alpha=0.3)
        axis.legend(fontsize=8)
    figure.tight_layout()
    figure.savefig(RESULTS / "skipped.png", dpi=130)


def cpu_count():
    text = (RESULTS / "environment.txt").read_text()
    return int(text.split("nproc ")[1].split()[0])


def spread(values, scale, digits):
    """'median (min-max)'"""
    low, middle, high = (scale * f(values) for f in (min, pd.Series.median, max))
    return f"{middle:,.{digits}f} ({low:,.{digits}f}-{high:,.{digits}f})"


def write_tables(rows):
    lines = [
        "# Results", "",
        "Made by `bench/plot.py` from `latency.csv`. Don't edit.",
        f"Median and (min-max) of {rows.rep.nunique()} runs. The machine and the settings are in "
        "`environment.txt`.", "",
        "- **Mops/s**: million requests per second, from the untimed phase",
        "- **p50 to p99.9**: microseconds, all requests. **hit p99.9**: only requests that were hits",
        "- **skipped**: inserts that v2 gave up, in % of misses", "",
    ]
    for workload, label in WORKLOADS.items():
        for pinned in (0, 1):
            for threads in sorted(rows.threads.unique()):
                panel = rows[(rows.workload == workload) & (rows.pinned == pinned)
                             & (rows.threads == threads)]
                lines += [f"## {label}, {threads} threads, {'pinned' if pinned else 'not pinned'}", "",
                          "| variant | Mops/s | hit ratio % | p50 | p99 | p99.9 | p99.99 | hit p99.9 "
                          "| skipped % |", "|---|---|---|---|---|---|---|---|---|"]
                for variant in VARIANTS:
                    mine = panel[panel.variant == variant]
                    if mine.empty:
                        continue
                    cells = [spread(mine.mops, 1, 2), spread(mine.hit_ratio, 100, 1)]
                    cells += [spread(mine[c], 1e-3, 2)
                              for c in ("p50_ns", "p99_ns", "p999_ns", "p9999_ns", "hit_p999_ns")]
                    skipped = (mine.skipped_inserts / mine.misses).median()
                    lines.append(f"| {variant} | " + " | ".join(cells) + f" | {100 * skipped:.1f} |")
                lines.append("")
    lines += lock_wait_table(rows)
    (RESULTS / "tables.md").write_text("\n".join(lines) + "\n")


def lock_wait_table(rows):
    lines = ["## Where the slowest 0.1% of the requests spend their time", "",
             "Read-heavy, not pinned, with locks that measure themselves (`bench/timed_lock.h`). "
             "Medians.", "",
             "| lock | threads | p99.9 µs | of that, waiting for the lock | times a lock was held "
             "> 100 µs | involuntary context switches |", "|---|---|---|---|---|---|"]
    for lock in ("mutex", "spin", "ticket"):
        for threads, mine in rows[rows.variant == f"s3-{lock}-waits"].groupby("threads"):
            m = mine.median(numeric_only=True)
            lines.append(f"| {lock} | {threads} | {m.p999_ns / 1000:,.1f} | "
                         f"{100 * m.slow_lock_wait_share:.0f}% | {m.long_holds:,.0f} | "
                         f"{m.involuntary_switches:,.0f} |")
    return lines


def check_hit_ratios(rows):
    """Caches with the same policy must have the same hit ratio, or the comparison is meaningless."""
    medians = rows.groupby(CONFIGURATION).hit_ratio.median()
    for reference, others in {"lru-mutex": ["rocksdb-lru"],
                              "s3-mutex": ["s3-spin", "s3-ticket", "v2-block", "v2"]}.items():
        for other in others:
            gap = 100 * (medians[other] - medians[reference])
            worst = gap.abs().idxmax()
            print(f"hit ratio of {other} minus {reference}: at most {gap.abs().max():.2f} points "
                  f"apart ({gap[worst]:+.2f} at {worst})")


DB_CACHES = {"belady": ("belady (version 3)", "#1f77b4", "-"),
             "rocksdb-hcc": ("RocksDB HyperClockCache", "#111111", "--"),
             "rocksdb-lru": ("RocksDB LRUCache", "#7f7f7f", "--")}


def plot_db_bench():
    """RocksDB's db_bench with three block caches. Lines are medians, bands min to max."""
    rows = pd.read_csv(RESULTS / "db_bench.csv")
    rounds = pd.read_csv(RESULTS / "db_bench_rounds.csv")
    figure, axes = plt.subplots(2, 2, figsize=(12, 8))
    panels = [(axes[0][0], "skewed", "ops_per_sec", 1e-3, "thousand reads per second"),
              (axes[0][1], "skewed", "hit_ratio", 100, "block cache hit ratio (%)"),
              (axes[1][0], "uniform", "ops_per_sec", 1e-3, "thousand reads per second")]
    ticks = sorted(rows.threads.unique())
    for cache, (label, colour, style) in DB_CACHES.items():
        for axis, workload, column, scale, _ in panels:
            group = rows[(rows.workload == workload) & (rows.cache == cache)].groupby("threads")
            values = group[column]
            axis.plot(values.median() * scale, style, marker="o", markersize=4, color=colour,
                      label=label)
            axis.fill_between(ticks, values.min() * scale, values.max() * scale, color=colour,
                              alpha=0.12, linewidth=0)
        mine = rounds[rounds.cache == cache]
        axes[1][1].plot(mine.requests_so_far / 1e6, 100 * mine.hit_ratio, style, marker="o",
                        markersize=4, color=colour, label=label)
    for axis, workload, column, _, label in panels:
        axis.set_xscale("log", base=2)
        axis.set_xticks(ticks, ticks)
        axis.set_xlabel("threads")
        axis.set_ylabel(label)
        what = "hit ratio" if column == "hit_ratio" else "throughput"
        axis.set_title(f"{workload} reads: {what}")
    axes[1][1].set_xlabel("million requests since the start")
    axes[1][1].set_ylabel("block cache hit ratio (%)")
    axes[1][1].set_title("skewed reads, 24 threads: how fast the caches learn")
    for axis in axes.flat:
        axis.grid(alpha=0.3)
    axes[0][0].legend(fontsize=8)
    figure.tight_layout()
    figure.savefig(RESULTS / "db_bench.png", dpi=130)


def write_rocksdb_tables():
    """Version 3 in our harness (v3.csv) and inside RocksDB (db_bench.csv): medians and ranges."""
    lines = ["# Version 3 in numbers", "",
             "Written by `bench/plot.py`. Medians of 5 runs, in brackets the range.", ""]
    rows = pd.read_csv(RESULTS / "v3.csv")
    lines += ["## In our harness (`v3.csv`, not pinned)", "",
              "Skipped: share of the misses whose insert was skipped.", ""]
    for workload, label in WORKLOADS.items():
        lines += [f"### {label}", "", "| threads | cache | Mops/s | p50 µs | p99.9 µs | p99.99 µs "
                  "| p99.9 µs, hits only | hit ratio % | skipped % |", "|" + "---|" * 9]
        panel = rows[rows.workload == workload]
        for (threads, variant), m in panel.groupby(["threads", "variant"]):
            cells = [spread(m.mops, 1, 1)]
            cells += [spread(m[c], 1e-3, 2) for c in ("p50_ns", "p999_ns", "p9999_ns", "hit_p999_ns")]
            cells += [spread(m.hit_ratio, 100, 1),
                      f"{100 * (m.skipped_inserts / m.misses).median():.0f}"]
            lines.append(f"| {threads} | {variant} | " + " | ".join(cells) + " |")
        lines.append("")
    rows = pd.read_csv(RESULTS / "db_bench.csv")
    lines += ["## Inside RocksDB (`db_bench.csv`)", ""]
    for workload in ("skewed", "uniform"):
        lines += [f"### {workload} reads", "", "| threads | cache | thousand reads/s | p50 µs | p99 µs "
                  "| p99.9 µs | p99.99 µs | hit ratio % |", "|" + "---|" * 8]
        for (threads, cache), m in rows[rows.workload == workload].groupby(["threads", "cache"]):
            cells = [spread(m.ops_per_sec, 1e-3, 0), spread(m.p50_us, 1, 1)]
            cells += [spread(m[c], 1, 0) for c in ("p99_us", "p999_us", "p9999_us")]
            lines.append(f"| {threads} | {cache} | " + " | ".join(cells) +
                         f" | {spread(m.hit_ratio, 100, 1)} |")
        lines.append("")
    (RESULTS / "v3_tables.md").write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    plot_hit_ratio()
    if (RESULTS / "real_traces.csv").exists():
        plot_real_traces()
    if (RESULTS / "latency.csv").exists():
        latency = pd.read_csv(RESULTS / "latency.csv")
        check_hit_ratios(latency)
        plot_against_threads(latency, "p999_ns", 1e-3, "p99.9 latency (µs)",
                             "Latency that 1 request in 1000 exceeds (lower is better)",
                             "latency.png")
        plot_against_threads(latency, "mops", 1, "million requests per second",
                             "Throughput (higher is better)", "throughput.png")
        plot_skipped(latency)
        write_tables(latency)
    if (RESULTS / "db_bench.csv").exists():
        plot_db_bench()
        write_rocksdb_tables()
