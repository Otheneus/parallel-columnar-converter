#!/usr/bin/env python3
"""Throughput benchmark: pcc vs pandas vs pyarrow.

Usage: bench.py <pcc binary> <data dir> <results dir>

Expects <data dir>/events.csv and <data dir>/events.jsonl (see run_bench.sh).
Every configuration runs REPS times; the median wall time is reported.
Throughput = input file bytes / end-to-end wall seconds (read + parse + encode + write).
"""
import csv
import json
import os
import platform
import statistics
import subprocess
import sys
import time

import pandas as pd
import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.json as pajson
import pyarrow.parquet as pq

REPS = 3
THREADS = [1, 2, 4, 8, os.cpu_count()]


def warm(path):
    with open(path, "rb") as f:
        while f.read(1 << 24):
            pass


def run_pcc(pcc, src, out, threads, fmt):
    r = subprocess.run([pcc, "convert", src, "-o", out, "--threads", str(threads), "--format", fmt, "--json"],
                       check=True, capture_output=True, text=True)
    return json.loads(r.stdout)


def pyarrow_csv(src, out, threads):
    pa.set_cpu_count(threads)
    pa.set_io_thread_count(threads)
    t0 = time.perf_counter()
    table = pacsv.read_csv(src, read_options=pacsv.ReadOptions(use_threads=threads > 1))
    t1 = time.perf_counter()
    pq.write_table(table, out)  # snappy, dictionary on: pyarrow defaults
    t2 = time.perf_counter()
    return t1 - t0, t2 - t1


def pyarrow_json(src, out, threads):
    pa.set_cpu_count(threads)
    pa.set_io_thread_count(threads)
    t0 = time.perf_counter()
    table = pajson.read_json(src, read_options=pajson.ReadOptions(use_threads=threads > 1))
    t1 = time.perf_counter()
    pq.write_table(table, out)
    t2 = time.perf_counter()
    return t1 - t0, t2 - t1


def pandas_csv(src, out):
    t0 = time.perf_counter()
    df = pd.read_csv(src, parse_dates=["ts"])
    t1 = time.perf_counter()
    df.to_parquet(out)  # pyarrow engine, snappy
    t2 = time.perf_counter()
    return t1 - t0, t2 - t1


def main():
    pcc, data, res = sys.argv[1], sys.argv[2], sys.argv[3]
    os.makedirs(res, exist_ok=True)
    out_dir = os.path.join(data, "out")
    os.makedirs(out_dir, exist_ok=True)
    src_csv = os.path.join(data, "events.csv")
    src_json = os.path.join(data, "events.jsonl")
    csv_bytes = os.path.getsize(src_csv)
    json_bytes = os.path.getsize(src_json)
    rows = []
    sizes = {}

    def record(tool, input_fmt, threads, input_bytes, times, extra=""):
        med = statistics.median(times)
        row = dict(tool=tool, input=input_fmt, threads=threads, input_mb=round(input_bytes / 1e6, 1),
                   median_s=round(med, 3), min_s=round(min(times), 3), max_s=round(max(times), 3),
                   mb_per_s=round(input_bytes / 1e6 / med, 1), runs=len(times), notes=extra)
        rows.append(row)
        print(row, flush=True)

    warm(src_csv)
    warm(src_json)

    # --- CSV -> pcc / parquet with pcc
    for fmt, ext in (("pcc", "pcc"), ("parquet", "parquet")):
        for t in THREADS:
            out = os.path.join(out_dir, f"pcc_{t}.{ext}")
            ts = [run_pcc(pcc, src_csv, out, t, fmt)["seconds"] for _ in range(REPS)]
            record(f"pcc -> {fmt}", "csv", t, csv_bytes, ts, "wall time reported by pcc (excludes process start)")
        sizes[f"pcc ({fmt})"] = os.path.getsize(out)

    # --- pyarrow
    for t in THREADS:
        out = os.path.join(out_dir, f"pyarrow_{t}.parquet")
        parts = [pyarrow_csv(src_csv, out, t) for _ in range(REPS)]
        record("pyarrow csv -> parquet", "csv", t, csv_bytes, [a + b for a, b in parts],
               "read %.2fs + write %.2fs (median run split)" % (statistics.median(p[0] for p in parts),
                                                                 statistics.median(p[1] for p in parts)))
    sizes["pyarrow (parquet, snappy)"] = os.path.getsize(out)

    # --- pandas (single-threaded C parser)
    out = os.path.join(out_dir, "pandas.parquet")
    parts = [pandas_csv(src_csv, out) for _ in range(REPS)]
    record("pandas read_csv -> to_parquet", "csv", 1, csv_bytes, [a + b for a, b in parts],
           "read %.2fs + write %.2fs" % (statistics.median(p[0] for p in parts), statistics.median(p[1] for p in parts)))
    sizes["pandas (parquet, snappy)"] = os.path.getsize(out)

    # --- JSON Lines
    n = os.cpu_count()
    for t in (1, n):
        o = os.path.join(out_dir, f"json_{t}.pcc")
        ts = [run_pcc(pcc, src_json, o, t, "pcc")["seconds"] for _ in range(REPS)]
        record("pcc -> pcc", "jsonl", t, json_bytes, ts)
    sizes_json = {"pcc (from jsonl)": os.path.getsize(o)}
    for t in (1, n):
        o = os.path.join(out_dir, f"pyarrow_json_{t}.parquet")
        parts = [pyarrow_json(src_json, o, t) for _ in range(REPS)]
        record("pyarrow json -> parquet", "jsonl", t, json_bytes, [a + b for a, b in parts])

    with open(os.path.join(res, "throughput.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)

    with open(os.path.join(res, "sizes.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["output", "input", "bytes", "mb", "pct_of_input", "pct_smaller"])
        w.writerow(["raw CSV", "csv", csv_bytes, round(csv_bytes / 1e6, 1), 100.0, 0.0])
        for k, v in sizes.items():
            w.writerow([k, "csv", v, round(v / 1e6, 1), round(100 * v / csv_bytes, 1), round(100 - 100 * v / csv_bytes, 1)])
        w.writerow(["raw JSON Lines", "jsonl", json_bytes, round(json_bytes / 1e6, 1), 100.0, 0.0])
        for k, v in sizes_json.items():
            w.writerow([k, "jsonl", v, round(v / 1e6, 1), round(100 * v / json_bytes, 1), round(100 - 100 * v / json_bytes, 1)])

    with open(os.path.join(res, "environment.txt"), "w") as f:
        cpu = subprocess.run(["sh", "-c", "grep -m1 'model name' /proc/cpuinfo | cut -d: -f2"],
                             capture_output=True, text=True).stdout.strip()
        f.write(f"cpu: {cpu} ({os.cpu_count()} logical CPUs)\n")
        f.write(f"os: {platform.platform()}\n")
        f.write(f"python {platform.python_version()}, pandas {pd.__version__}, pyarrow {pa.__version__}\n")
        f.write(subprocess.run(["sh", "-c", "g++ --version | head -1"], capture_output=True, text=True).stdout)
        f.write(f"reps per configuration: {REPS} (median reported)\n")


if __name__ == "__main__":
    main()
