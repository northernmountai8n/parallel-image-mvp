import argparse
import csv
import json
import os
import tempfile
from pathlib import Path
from statistics import mean


def load(directory, name):
    return json.loads((directory / name).read_text(encoding="utf-8"))


def write_csv(path, rows):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("evidence", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    cache = tempfile.TemporaryDirectory(prefix="tileos-matplotlib-")
    os.environ.setdefault("MPLCONFIGDIR", cache.name)
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    policies = load(args.evidence, "policy-benchmark.json")
    rows = [{key: row[key] for key in ("policy", "high_wait_ms", "normal_turnaround_ms", "makespan_ms")}
            for row in policies["policies"]]
    write_csv(args.output / "policy.csv", rows)
    labels = [r["policy"].replace("strict_priority", "Strict priority").replace("predictable_wfq", "WFQ 3:1")
              .replace("fifo", "FIFO").replace("sjf", "SJF").replace("aging", "Aging") for r in rows]
    fig, axes = plt.subplots(1, 3, figsize=(12.8, 4.1), layout="constrained")
    for ax, metric, title in zip(axes, ("high_wait_ms", "normal_turnaround_ms", "makespan_ms"),
                               ("High-priority initial wait", "Normal-job turnaround", "Makespan")):
        bars = ax.bar(labels, [r[metric] for r in rows], color=["#8fa6c3"]*4+["#237a70"])
        ax.bar_label(bars, fmt="%.1f", padding=3, fontsize=9)
        ax.set_title(title, fontsize=11)
        ax.set_ylabel("Time (ms)")
        ax.tick_params(axis="x", labelrotation=25, labelsize=8)
        ax.set_ylim(0, max(r[metric] for r in rows)*1.25)
        ax.spines[["right", "top"]].set_visible(False)
    fig.suptitle(f"Real Linux policy experiment | {policies['workers']} workers | 2 repetitions | delay=0\n"
                 "Compute and IPC only; no inode persistence or online pixel oracle", fontsize=12)
    for suffix in ("png", "svg"):
        fig.savefig(args.output / f"policy-comparison.{suffix}", dpi=180)
    plt.close(fig)

    runs = load(args.evidence, "speculation-comparison.json")
    write_csv(args.output / "speculation.csv", [{k: r[k] for k in ("speculation", "repeat", "elapsed_ms", "total", "dispatches")}
                                               for r in runs])
    grouped = [[r["elapsed_ms"] for r in runs if r["speculation"] == enabled] for enabled in (False, True)]
    fig, ax = plt.subplots(figsize=(7.1, 4.6), layout="constrained")
    bars = ax.bar([0, 1], [mean(g) for g in grouped], width=.55, color=["#8fa6c3", "#237a70"])
    for x, values in enumerate(grouped):
        ax.scatter([x-.05, x+.05], values, color="#162433", zorder=3, s=35)
    ax.bar_label(bars, fmt="%.1f ms", padding=8)
    ax.set_xticks([0, 1], ["Speculation OFF\n4 dispatches / 4 tiles", "Speculation ON\n5 dispatches / 4 tiles"])
    ax.set_ylabel("Job completion latency (ms)")
    ax.set_title("Controlled straggler: real worker adds 900ms waiting\n4 workers; demo delay=140ms; n=2 per mode; dots are samples", fontsize=11)
    ax.spines[["right", "top"]].set_visible(False)
    ax.set_ylim(0, max(max(g) for g in grouped)*1.25)
    for suffix in ("png", "svg"):
        fig.savefig(args.output / f"speculation-comparison.{suffix}", dpi=180)
    plt.close(fig)

    recovery = load(args.evidence, "recovery.json")
    write_csv(args.output / "recovery.csv", [{k: r[k] for k in ("phase", "before_committed", "total", "recomputed", "recovery_ms", "serial_match")}
                                           for r in recovery])
    print("Created two PNG/SVG figures and three CSV tables in", args.output)
    cache.cleanup()


if __name__ == "__main__":
    main()
