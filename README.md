# Parallel Columnar Converter

A C++17 tool that converts CSV or JSON Lines into columnar storage: a small custom binary format
(`.pcc`) with per-column dictionary / RLE / delta encoding, or Parquet through Apache Arrow.
The input is split into chunks at newline boundaries and parsed in parallel on a thread pool. The
parsed chunks are merged into row groups and each column is encoded in parallel. A reader and
verifier decodes the output and checks it value by value against the source.

> **Parallel Columnar Converter** (C++17, Apache Arrow, multithreading): converts CSV/JSON to a
> columnar format with chunked parallel parsing and dictionary/RLE encoding. Reaches **1,138 MB/s on
> 20 threads (9.5× pandas)**, with output **66% smaller than the raw CSV**.

All of those numbers come from the benchmark below (784 MB CSV, 7M rows, i9-13900H, WSL2). The
parts that were not tested are listed under [What was and wasn't tested](#what-was-and-wasnt-tested).

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release            # core + .pcc only
cmake --build build -j && ctest --test-dir build --output-on-failure

# with Parquet: point at any Arrow C++ install, or at the pyarrow wheel (it ships headers + libs)
pip install pyarrow==26.0.1
cmake -S . -B build -DPCC_WITH_PARQUET=ON \
      -DPCC_ARROW_ROOT=$(python -c 'import os,pyarrow;print(os.path.dirname(pyarrow.__file__))')
```

The core is C++17. Arrow 23 and newer only compile as C++20, so `src/parquet_io.cc` is the one
file built as C++20. Its header (`include/pcc/parquet_io.h`) does not use any Arrow types. No sudo
is needed: on this machine Arrow came from the manylinux pyarrow wheel. The tool runs on Linux
(it uses POSIX `mmap`).

## Usage

```bash
pcc gen 7000000 -o events.csv                 # synthetic dataset (also --jsonl)
pcc convert events.csv -o events.pcc          # auto: threads = cores, encodings chosen per column
pcc convert events.csv -o events.parquet      # Parquet (snappy) via Arrow
pcc convert data.jsonl -o data.pcc --threads 8 --type zip=string --encoding plain
pcc info events.pcc                           # schema, per-column encodings and sizes
pcc cat events.pcc --limit 10                 # decode back to CSV
pcc verify events.csv events.pcc              # full round-trip check (also works on .parquet)
```

## Design

```
            mmap input
                │
   infer schema from first 1000 rows (int64 > float64 > timestamp > string)
                │
   split [data_start, EOF) into ~4 MiB chunks, each ending after '\n'
                │
   ┌────────────┴──────── thread pool (N workers) ───────────────────────┐
   │ parse task per chunk  → typed column buffers (+ validity)            │
   │ per row group (16 consecutive chunks ≈ 64 MiB of input):             │
   │   one task per column: merge the chunk pieces → choose encoding →   │
   │   encode (pcc) or build an Arrow array (parquet)                     │
   └────────────┬─────────────────────────────────────────────────────────┘
                │ driver thread: writes row groups in input order
                ▼
        .pcc file  /  .parquet file
```

* **Chunking** (`split_chunks`). Chunk boundaries depend only on `--chunk-mb`, not on the thread
  count, so the output is **byte-identical for any number of threads**. A test checks this.
* **Pipeline** (`convert_file`). The driver keeps a bounded window of parse tasks in flight
  (`max(2·threads, 2·chunks_per_row_group)`), which caps memory at a few hundred MB for any input
  size. Row group *g*'s columns are encoded while the chunks of row groups *g+1…* are being parsed.
  The driver only collects futures and writes.
* **Parsing**. CSV supports RFC 4180 quoting (`"a,b"`, `""` escapes, CRLF, blank lines). An
  unquoted empty field is null and a quoted empty field is `""`. JSON Lines takes flat objects:
  strings with all escapes including surrogate pairs, numbers, booleans (stored as 0/1 int64),
  `null`, and missing keys (null). Numbers go through `std::from_chars`. Timestamps
  (`YYYY-MM-DD[ T]HH:MM:SS[.ffffff][Z]`) become int64 microseconds (UTC).
* **Encodings** (`src/encoding.cc`). Every column chunk gets the *smallest* of the candidates
  below. Each estimate is an exact one-pass size computation, not a heuristic:

  | encoding | applies to | layout |
  |---|---|---|
  | PLAIN | all | raw 8-byte values; strings as (varint len, bytes) |
  | RLE   | all | (varint run, value) pairs; ints as zigzag varints |
  | DICT  | all | dictionary + codes, either bit-packed at `ceil(log2(dict))` bits or RLE'd, whichever is smaller |
  | DELTA | int64, timestamp | first value, then zigzag-varint deltas |

  A dictionary is only built if fewer than 85% of the first 4096 values are distinct, and it is
  dropped once it grows past `min(2^20, rows/2)` entries. Null slots hold the previous value, so
  they do not break runs or deltas. The validity bitmap is stored only when the chunk has nulls.
* **File format** (`include/pcc/format.h`). `PCC1` header, then column chunks, then a varint
  footer with the schema, row-group row counts and per-chunk offset/size/encoding/null count, then
  `u64 footer_len` and `PCC1`. The reader checks bounds on every read and rejects truncated or
  corrupt input (this is tested).
* **Parquet** (`src/parquet_io.cc`). Column buffers are moved into Arrow arrays without copying
  (`Buffer::FromVector`). Each row group is written with `NewBufferedRowGroup` + `WriteRecordBatch`,
  with Arrow's column-parallel writer turned on. The output is snappy-compressed with dictionaries
  enabled, which is the same as the pandas/pyarrow defaults.

## Benchmark

**Setup.** Intel i9-13900H laptop CPU (6 P-cores with Hyper-Threading + 8 E-cores = 20 logical
CPUs; N = 20), 16 GB RAM in WSL, WSL2 Ubuntu 24.04, g++ 13.3 `-O3` (CMake Release), Python 3.12.3, pandas 3.1.1,
pyarrow 26.0.1. Files are on the WSL ext4 disk and the input was in the page cache (warm runs).
Each configuration ran 3 times and the median is reported. Throughput = input bytes / end-to-end
wall time (read + parse + encode + write output). For pcc this is the time the tool reports itself,
from start to output close, excluding process start-up (about 1 ms). For Python it covers
`read_*` through `write_table`/`to_parquet`, excluding interpreter start and imports. Raw data:
[`bench/results/`](bench/results). Driver: [`bench/run_bench.sh`](bench/run_bench.sh),
[`bench/bench.py`](bench/bench.py).

**Dataset.** `pcc gen 7000000`, a deterministic synthetic clickstream: **783.5 MB, 7,000,000 rows,
14 columns**. The columns are a sequential id, a millisecond timestamp, a random user_id, a 16-hex
session id, country (25 values, skewed), device (5), event_type (8), url (~40k distinct, skewed),
status_code (4), price (float, null for 90% of rows), quantity (int, nullable), latency_ms
(log-normal float), is_premium (0/1) and ingest_batch (changes every 50k rows). There is also a
JSON Lines version of the first 1M rows (277 MB).

### Throughput, CSV → columnar (MB/s of input, median of 3)

| threads | pcc → .pcc | pcc → Parquet | pyarrow `csv.read_csv` + `write_table` | pandas `read_csv` + `to_parquet` |
|---:|---:|---:|---:|---:|
| 1  | 218 | 189 | 108 | **120** (single-threaded) |
| 2  | 435 | 335 | 157 | |
| 4  | 767 | 493 | 178 | |
| 8  | 1,050 | 564 | 208 | |
| 20 | **1,138** | 481 | 186 | |

![throughput](docs/throughput.png)

* At 20 threads, pcc → .pcc runs at 1,138 MB/s (0.69 s for 784 MB): **9.5× pandas** and 6.1× the
  best pyarrow result. On a single thread it is 1.8× pandas.
* pcc → Parquet peaks at 564 MB/s on 8 threads, 2.7× faster than pyarrow at the same thread count.
  It stops scaling because Arrow's Parquet column writer runs on the driver thread, and with
  `use_threads` it parallelises only *within* a row group, competing with our pool for cores. At 20
  threads the two pools oversubscribe the 20 logical CPUs and it gets slower.
* pyarrow's CSV *reader* scales well (4.1 s → 0.46 s). Its end-to-end time is dominated by a
  single-threaded `write_table` (≈3.2–3.8 s).
* Scaling from 8 to 20 threads is small for every tool. The extra 12 logical CPUs are E-cores and
  hyperthreads, and at about 1 GB/s the work becomes memory-bandwidth and page-fault bound.

**JSON Lines** (277 MB, 1M rows): pcc → .pcc runs at 282 MB/s on 1 thread and **1,587 MB/s on 20**.
pyarrow `json.read_json` + `write_table` runs at 136 / 393 MB/s.

### Output size

| output | MB | vs raw CSV |
|---|---:|---:|
| raw CSV | 783.5 | — |
| **pcc (.pcc, auto encodings, no general-purpose compression)** | **264.2** | **−66.3%** |
| pcc → Parquet (snappy) | 289.5 | −63.1% |
| pandas `to_parquet` (snappy) | 286.2 | −63.5% |
| pyarrow `write_table` (snappy) | 294.3 | −62.4% |
| JSON Lines input (277.2 MB) → .pcc | 39.6 | −85.7% of the JSONL |

![sizes](docs/sizes.png)

Encodings that were chosen automatically for the CSV dataset (`pcc convert` report, all 12 row groups):

| column | type | plain bytes | encoded | ratio | encoding |
|---|---|---:|---:|---:|---|
| id | int64 | 56.0 M | 7.0 M | 12.5% | delta |
| ts | timestamp | 56.0 M | 17.7 M | 31.5% | delta |
| user_id | int64 | 56.0 M | 20.9 M | 37.3% | delta (random ints < 1e6 → ~3-byte varints) |
| session_id | string | 119.0 M | 119.0 M | 100% | plain (high cardinality) |
| country | string | 21.0 M | 4.4 M | 20.8% | dict (5-bit codes) |
| device | string | 51.0 M | 2.6 M | 5.2% | dict |
| event_type | string | 60.5 M | 2.6 M | 4.3% | dict |
| url | string | 115.1 M | 23.1 M | 20.1% | dict |
| status_code | int64 | 56.0 M | 1.75 M | 3.1% | dict (2-bit codes) |
| price | float64 | 56.0 M | 6.6 M | 11.7% | dict |
| quantity | int64 | 56.0 M | 1.7 M | 3.0% | rle |
| latency_ms | float64 | 56.0 M | 56.0 M | 100% | plain |
| is_premium | int64 | 56.0 M | 0.9 M | 1.6% | dict (1-bit codes) |
| ingest_batch | int64 | 56.0 M | 816 B | 0.0% | rle |

The two plain high-entropy columns (session_id and latency_ms) make up 66% of the .pcc file. A
general-purpose codec on top (e.g. zstd per chunk) would help there, but it was left out on purpose
(see below).

## Tests

`ctest` runs `tests/tests.cc`, about 24.7k checks:

* timestamp parsing/formatting, including 2,000 random round trips, leap days, pre-1970 dates and
  rejection of invalid dates;
* CSV quoting/escaping, CRLF, blank lines, null vs empty string, field-count and type errors;
* JSON Lines escapes (`é`, surrogate pairs), missing/extra keys, booleans, null, and
  rejection of duplicate keys and nested values;
* schema inference;
* chunk splitting invariants;
* every encoding × every type × 5 data patterns (constant, runs, low-cardinality, random, sorted)
  × 5 sizes (0 to 20k) × with and without nulls, including -0.0 and NaN, all encode → decode equal;
* automatic selection (RLE for long runs, DICT for low-cardinality strings, DELTA for sorted
  timestamps, PLAIN for random doubles);
* truncated chunks and files are rejected;
* end-to-end CSV and JSONL → .pcc with 1, 3 and 8 threads, small chunks and several row groups:
  full value comparison against the input, plus byte-identical output across thread counts;
* end-to-end CSV → Parquet → read back through Arrow → full comparison (when built with Arrow).

CI (GitHub Actions, `.github/workflows/ci.yml`) builds and tests both without Arrow and with Arrow
(from the pyarrow 26 wheel). It then smoke-tests `gen → convert → verify` for CSV, JSONL and
Parquet, and opens the Parquet file with pyarrow.

## What was and wasn't tested

Tested / measured:
* Everything in the tables above, run once as a 3-rep matrix on one machine (WSL2 on a laptop, not
  a quiet dedicated server). Run-to-run spread was mostly within ±5–10% (min/max are in
  `bench/results/throughput.csv`).
* Full round-trip verification of the 7M-row benchmark outputs: `pcc verify` passed for both the
  .pcc and the Parquet file, and for the 1M-row JSONL → .pcc.
* Parquet files written by pcc are read back by Arrow C++ in the tests, and by pyarrow in CI.

Not tested / limitations:
* **Cold cache**: all runs read the input from the page cache. Disk-bound conversion was not
  measured.
* Only one synthetic dataset was used. Real-world CSVs with wide text columns or many quoted fields
  will parse more slowly.
* pandas was run with its default C parser (single-threaded) and `parse_dates=["ts"]`.
  `engine="pyarrow"` was not benchmarked.
* Quoted fields with **embedded newlines** are rejected, because chunk splitting does not track
  quotes. Nested JSON objects/arrays are not supported.
* Types are inferred from the first 1000 rows (`--infer-rows`). A later value that doesn't fit
  (e.g. a float in an int column) stops the conversion with an error pointing at the byte offset;
  `--type col=...` overrides the inferred type. There is no automatic type widening.
* Integers that overflow int64, and timestamps with more than 6 fractional digits or a timezone
  offset other than `Z`, are not parsed as those types.
* No general-purpose compression (zstd/snappy) in .pcc, and no statistics (min/max) or predicate
  pushdown in the reader. The reader loads the whole file into memory.
* Linux only (POSIX mmap). Little-endian only. Not tested on macOS/Windows or with sanitizers or
  fuzzing.
* The Parquet path was only tested with Arrow 26.0.1 from the pyarrow wheel.

## Layout

```
include/pcc/   column.h parse.h encoding.h format.h converter.h thread_pool.h generate.h parquet_io.h util.h
src/           column.cc parse.cc encoding.cc format.cc converter.cc generate.cc parquet_io.cc (C++20)
tools/pcc.cc   CLI
tests/         unit and round-trip tests
bench/         bench.py, run_bench.sh, plot.py, results/*.csv
docs/          charts
```
