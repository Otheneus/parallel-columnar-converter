#!/usr/bin/env bash
# Generates the dataset (if missing) and runs the benchmark matrix.
# Usage: bench/run_bench.sh <build dir> <data dir> [results dir]
# Needs python3 with pandas + pyarrow importable (set PYTHONPATH if they live elsewhere).
set -euo pipefail
BUILD=${1:?build dir}
DATA=${2:?data dir}
RES=${3:-$(dirname "$0")/results}
mkdir -p "$DATA" "$RES"
[ -f "$DATA/events.csv" ] || "$BUILD/pcc" gen 7000000 -o "$DATA/events.csv"
[ -f "$DATA/events.jsonl" ] || "$BUILD/pcc" gen 1000000 -o "$DATA/events.jsonl" --jsonl
python3 "$(dirname "$0")/bench.py" "$BUILD/pcc" "$DATA" "$RES"
# per-column encodings chosen for the CSV dataset
"$BUILD/pcc" convert "$DATA/events.csv" -o "$DATA/out/encodings.pcc" > "$RES/pcc_convert_report.txt"
"$BUILD/pcc" verify "$DATA/events.csv" "$DATA/out/encodings.pcc" >> "$RES/pcc_convert_report.txt"
