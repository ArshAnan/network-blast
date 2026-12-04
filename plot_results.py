#!/usr/bin/env python3
"""plot_results.py - Step 7.3: graphs and tables from run_experiments.sh output.

Usage: python3 plot_results.py [results_dir]      (default: results)

Reads   sender_t<ms>.csv, receiver_t<ms>.csv, runs.csv
Writes  throughput_vs_loss.png  (Fig. 1: the graph the project PDF asks for)
        timeouts_retransmits.png (Fig. 2: why the curve drops)
        summary.csv / summary.md (one row per timeout and loss rate)
        per_run.md               (every run: packets lost, throughput, md5)

Needs only Python 3 and matplotlib.
"""
import csv
import glob
import os
import re
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

OUT = sys.argv[1] if len(sys.argv) > 1 else "results"

# Colors: categorical slots 1-2 (validated: CVD dE 26.6, normal dE 35.2);
# the orange is under 3:1 on white, so every series is also direct-labeled,
# has its own marker, and the numbers are in summary.md.
SERIES = ["#257de0", "#f47230"]
MARKERS = ["o", "s"]
INK, INK2, GRID, AXIS = "#191919", "#666666", "#e7e7e7", "#c2c2c2"


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def key(p, seed):
    return (round(float(p), 4), int(seed))


def load():
    runs = read_csv(os.path.join(OUT, "runs.csv"))
    rows = []
    for spath in sorted(glob.glob(os.path.join(OUT, "sender_t*.csv"))):
        t = int(re.search(r"sender_t(\d+)\.csv$", spath).group(1))
        sender = {key(r["p"], r["seed"]): r for r in read_csv(spath)}
        rpath = os.path.join(OUT, f"receiver_t{t}.csv")
        recv = {key(r["p"], r["seed"]): r for r in read_csv(rpath)} if os.path.exists(rpath) else {}
        for run in runs:
            if int(run["timeout_ms"]) != t:
                continue
            s = sender.get(key(run["p"], run["seed_s"]))
            r = recv.get(key(run["p"], run["seed_r"]))
            if s is None:
                print(f"warning: no sender row for t={t} p={run['p']} run {run['run']}")
                continue
            ok = (run["sender_exit"] == "0" and run["receiver_exit"] == "0"
                  and run["md5_ok"] == "1" and s["ok"] == "1")
            sent = int(s["pkts_sent"]) + (int(r["pkts_sent"]) if r else 0)
            lost = int(s["pkts_dropped"]) + (int(r["pkts_dropped"]) if r else 0)
            rows.append(dict(
                t=t, p=float(run["p"]), run=int(run["run"]), ok=ok,
                tput=float(s["throughput_MBps"]), ms=float(s["transfer_ms"]),
                sent=sent, lost=lost,
                s_sent=int(s["pkts_sent"]), s_lost=int(s["pkts_dropped"]),
                r_sent=int(r["pkts_sent"]) if r else 0,
                r_lost=int(r["pkts_dropped"]) if r else 0,
                resent=int(s["recs_resent"]), records=int(s["records"]),
                timeouts=int(s["blast_over_timeouts"]), rounds=int(s["rounds"]),
                data_sent=int(s["data_pkts"]), data_recv=int(r["data_pkts"]) if r else None,
                rec_size=int(s["rec_size"]), gap_us=int(s["gap_us"]),
                # share of the transfer spent waiting out IS_BLAST_OVER timeouts
                wait_pct=min(100.0, 100.0 * int(s["blast_over_timeouts"]) * t
                             / max(float(s["transfer_ms"]), 1e-9)),
            ))
    return rows


def summarize(rows):
    groups = {}
    for r in rows:
        groups.setdefault((r["t"], r["p"]), []).append(r)
    out = []
    for (t, p), g in sorted(groups.items(), key=lambda kv: (-kv[0][0], kv[0][1])):
        tp = [r["tput"] for r in g]
        out.append(dict(
            timeout_ms=t, p=p, runs=len(g), ok_runs=sum(r["ok"] for r in g),
            median_MBps=st.median(tp), mean_MBps=st.mean(tp),
            min_MBps=min(tp), max_MBps=max(tp),
            median_transfer_ms=st.median(r["ms"] for r in g),
            mean_pkts_sent=st.mean(r["sent"] for r in g),
            mean_pkts_lost=st.mean(r["lost"] for r in g),
            measured_loss_pct=100 * sum(r["lost"] for r in g) / max(1, sum(r["sent"] for r in g)),
            mean_recs_resent=st.mean(r["resent"] for r in g),
            mean_timeouts=st.mean(r["timeouts"] for r in g),
            max_timeouts=max(r["timeouts"] for r in g),
            median_wait_pct=st.median(r["wait_pct"] for r in g),
        ))
    return out


def style(ax):
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color(AXIS)
    ax.tick_params(colors=INK2, labelsize=9)
    ax.grid(True, axis="y", which="major", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    ax.xaxis.label.set_color(INK2)
    ax.yaxis.label.set_color(INK2)


def series_label(t):
    return f"{t} ms timeout" + (" (default)" if t == 500 else "")


def fig_throughput(rows, summary, path):
    fig, ax = plt.subplots(figsize=(8, 4.8), dpi=150)
    style(ax)
    ts = sorted({s["timeout_ms"] for s in summary}, reverse=True)
    for i, t in enumerate(ts):
        c, m = SERIES[i % 2], MARKERS[i % 2]
        pts = [r for r in rows if r["t"] == t]
        ax.scatter([100 * r["p"] for r in pts], [max(r["tput"], 1e-3) for r in pts],
                   s=12, color=c, alpha=0.3, linewidths=0, zorder=2)
        ss = [s for s in summary if s["timeout_ms"] == t]
        x = [100 * s["p"] for s in ss]
        med = [s["median_MBps"] for s in ss]
        lo = [s["median_MBps"] - s["min_MBps"] for s in ss]
        hi = [s["max_MBps"] - s["median_MBps"] for s in ss]
        ax.errorbar(x, med, yerr=[lo, hi], color=c, linewidth=2, elinewidth=1,
                    capsize=0, marker=m, markersize=6, markeredgecolor="white",
                    markeredgewidth=1.5, label=series_label(t), zorder=3)
        ax.annotate(series_label(t), (x[-1], med[-1]), xytext=(8, 0),
                    textcoords="offset points", va="center", fontsize=9, color=INK)
    # The flat part of the curve is the sender's pacing, not the network.
    r0 = rows[0]
    ceiling = 16 * r0["rec_size"] / (r0["gap_us"] * 1e-6) / 1e6 if r0["gap_us"] else None
    if ceiling:
        ax.axhline(ceiling, color=INK2, linewidth=1, linestyle=(0, (4, 3)), zorder=1)
        ax.text(100 * max(r["p"] for r in rows), ceiling * 0.82,
                f"pacing limit: 16 x {r0['rec_size']} B every {r0['gap_us']} us "
                f"= {ceiling:.0f} MB/s", fontsize=8, color=INK2, ha="right", va="top")
    ax.set_yscale("log")
    ax.set_xlabel("Packet-loss rate p (%), garbler on both sender and receiver")
    ax.set_ylabel("Throughput (MB/s, log scale)")
    n = max(s["runs"] for s in summary)
    fig.suptitle("BLAST throughput vs. packet-loss rate", x=0.02, y=0.975, ha="left",
                 fontsize=12, color=INK)
    fig.text(0.02, 0.92, f"12 MB file, 1024-byte records, M = 5000. Line: median of "
             f"{min(s['runs'] for s in summary)}-{n} runs per point; bar: min-max; "
             "dots: individual runs", ha="left", fontsize=8, color=INK2)
    ax.legend(frameon=False, fontsize=9, loc="lower left", labelcolor=INK2)
    ax.set_xlim(-1, 100 * max(r["p"] for r in rows) + 9)
    fig.tight_layout(rect=(0, 0, 1, 0.93))
    fig.savefig(path)
    plt.close(fig)


def fig_explain(summary, path):
    fig, axes = plt.subplots(1, 3, figsize=(12, 3.9), dpi=150)
    ts = sorted({s["timeout_ms"] for s in summary}, reverse=True)
    panels = [("mean_timeouts", "IS_BLAST_OVER timeouts per run (mean)"),
              ("mean_recs_resent", "Records retransmitted per run (mean)"),
              ("median_wait_pct", "Time in timeouts (% of transfer, median)")]
    for ax, (field, title) in zip(axes, panels):
        style(ax)
        for i, t in enumerate(ts):
            ss = [s for s in summary if s["timeout_ms"] == t]
            ax.plot([100 * s["p"] for s in ss], [s[field] for s in ss], color=SERIES[i % 2],
                    marker=MARKERS[i % 2], linewidth=2, markersize=6,
                    markeredgecolor="white", markeredgewidth=1.5, label=series_label(t))
        ax.set_title(title, loc="left", fontsize=10, color=INK)
        ax.set_xlabel("Packet-loss rate p (%)")
    axes[2].set_ylim(0, 105)
    axes[2].legend(frameon=False, fontsize=8, labelcolor=INK2, loc="lower right")
    fig.text(0.01, 0.015, "In the first two panels the series lie on top of each other: the "
             "garbler seeds are fixed, so both timeouts see the same losses, timeouts and "
             "retransmissions. Only the time each timeout costs differs.",
             fontsize=8, color=INK2, ha="left")
    fig.tight_layout(rect=(0, 0.05, 1, 1))
    fig.savefig(path)
    plt.close(fig)


def write_tables(rows, summary):
    cols = list(summary[0].keys())
    with open(os.path.join(OUT, "summary.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for s in summary:
            w.writerow({k: (f"{v:.4f}" if isinstance(v, float) else v) for k, v in s.items()})

    with open(os.path.join(OUT, "summary.md"), "w") as f:
        f.write("| timeout | p | runs (ok) | median MB/s | mean | min | max | "
                "pkts sent | pkts lost | measured loss | records resent | timeouts (mean / max) "
                "| time in timeouts |\n")
        f.write("|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n")
        for s in summary:
            f.write(f"| {s['timeout_ms']} ms | {100*s['p']:g}% | {s['runs']} ({s['ok_runs']}) "
                    f"| {s['median_MBps']:.2f} | {s['mean_MBps']:.2f} | {s['min_MBps']:.2f} "
                    f"| {s['max_MBps']:.2f} | {s['mean_pkts_sent']:.0f} | {s['mean_pkts_lost']:.0f} "
                    f"| {s['measured_loss_pct']:.1f}% | {s['mean_recs_resent']:.0f} "
                    f"| {s['mean_timeouts']:.1f} / {s['max_timeouts']} "
                    f"| {s['median_wait_pct']:.0f}% |\n")

    with open(os.path.join(OUT, "per_run.md"), "w") as f:
        f.write("| timeout | p | run | packets sent (sender + receiver) | packets lost "
                "(sender + receiver) | records resent | timeouts | transfer ms | MB/s | md5 |\n")
        f.write("|---:|---:|---:|---:|---:|---:|---:|---:|---:|:---:|\n")
        for r in sorted(rows, key=lambda r: (-r["t"], r["p"], r["run"])):
            f.write(f"| {r['t']} ms | {100*r['p']:g}% | {r['run']} "
                    f"| {r['sent']} ({r['s_sent']} + {r['r_sent']}) "
                    f"| {r['lost']} ({r['s_lost']} + {r['r_lost']}) | {r['resent']} "
                    f"| {r['timeouts']} | {r['ms']:.1f} | {r['tput']:.2f} "
                    f"| {'ok' if r['ok'] else 'FAIL'} |\n")


def main():
    rows = load()
    if not rows:
        sys.exit(f"no runs found in {OUT}/")
    summary = summarize(rows)
    fig_throughput(rows, summary, os.path.join(OUT, "throughput_vs_loss.png"))
    fig_explain(summary, os.path.join(OUT, "timeouts_retransmits.png"))
    write_tables(rows, summary)
    bad = [r for r in rows if not r["ok"]]
    print(f"{len(rows)} runs ({len(bad)} failed) -> {OUT}/throughput_vs_loss.png, "
          "timeouts_retransmits.png, summary.csv, summary.md, per_run.md")


if __name__ == "__main__":
    main()
