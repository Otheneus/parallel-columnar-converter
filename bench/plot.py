#!/usr/bin/env python3
"""Draws docs/throughput.png and docs/sizes.png from bench/results/*.csv."""
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

here = os.path.dirname(os.path.abspath(__file__))
res = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "results")
docs = os.path.join(here, "..", "docs")
os.makedirs(docs, exist_ok=True)

rows = list(csv.DictReader(open(os.path.join(res, "throughput.csv"))))
csv_rows = [r for r in rows if r["input"] == "csv"]

series = [("pcc -> pcc", "#2a6fdb", "o"), ("pcc -> parquet", "#16a085", "s"),
          ("pyarrow csv -> parquet", "#e67e22", "^")]
fig, ax = plt.subplots(figsize=(8, 4.8))
for name, color, marker in series:
    pts = sorted((int(r["threads"]), float(r["mb_per_s"])) for r in csv_rows if r["tool"] == name)
    ax.plot([p[0] for p in pts], [p[1] for p in pts], marker=marker, color=color, label=name, linewidth=2)
    x, y = pts[-1]
    ax.annotate(f"{y:.0f}", (x, y), textcoords="offset points", xytext=(6, -3), color=color, fontsize=9)
pandas = [float(r["mb_per_s"]) for r in csv_rows if r["tool"].startswith("pandas")]
if pandas:
    ax.axhline(pandas[0], color="#7f8c8d", linestyle="--", label=f"pandas (1 thread): {pandas[0]:.0f} MB/s")
threads = sorted({int(r["threads"]) for r in csv_rows})
ax.set_xscale("log", base=2)
ax.set_xticks(threads)
ax.set_xticklabels([str(t) for t in threads])
ax.set_xlabel("threads")
ax.set_ylabel("throughput (MB/s of input CSV)")
ax.set_title("CSV (784 MB, 7M rows) -> columnar, end to end")
ax.grid(True, alpha=0.3)
ax.legend()
fig.tight_layout()
fig.savefig(os.path.join(docs, "throughput.png"), dpi=130)

sizes = [r for r in csv.DictReader(open(os.path.join(res, "sizes.csv"))) if r["input"] == "csv"]
fig, ax = plt.subplots(figsize=(8, 3.6))
names = [r["output"] for r in sizes]
mb = [float(r["mb"]) for r in sizes]
colors = ["#95a5a6"] + ["#2a6fdb" if n.startswith("pcc") else "#e67e22" for n in names[1:]]
bars = ax.barh(names, mb, color=colors)
for b, r in zip(bars, sizes):
    label = f"{float(r['mb']):.0f} MB" + ("" if r["output"] == "raw CSV" else f"  (-{float(r['pct_smaller']):.0f}%)")
    ax.text(b.get_width() + 5, b.get_y() + b.get_height() / 2, label, va="center", fontsize=9)
ax.invert_yaxis()
ax.set_xlabel("MB")
ax.set_xlim(0, max(mb) * 1.25)
ax.set_title("Output size vs raw CSV")
fig.tight_layout()
fig.savefig(os.path.join(docs, "sizes.png"), dpi=130)
print("wrote", os.path.join(docs, "throughput.png"), os.path.join(docs, "sizes.png"))
