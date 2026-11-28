// Parquet output/input through Apache Arrow. Only built with -DPCC_WITH_PARQUET=ON.
// The header is plain C++17; the implementation is compiled as C++20 because
// Arrow >= 23 headers require it.
#pragma once

#include <memory>
#include <string>

#include "pcc/column.h"
#include "pcc/converter.h"

namespace pcc {

// compression: "snappy" (pandas/pyarrow default), "zstd", "none".
std::unique_ptr<Sink> make_parquet_sink(const std::string& compression, size_t threads);

// Reads a Parquet file written by this tool (int64/double/string/timestamp columns).
Table read_parquet(const std::string& path);

}  // namespace pcc
