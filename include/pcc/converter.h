// The parallel conversion pipeline and output sinks.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pcc/column.h"
#include "pcc/encoding.h"
#include "pcc/parse.h"

namespace pcc {

// Something a sink computed for one column of a row group, in a worker thread.
struct PreparedColumn {
  virtual ~PreparedColumn() = default;
};

struct ColumnReport {
  std::string name;
  Type type = Type::String;
  uint64_t plain_bytes = 0, encoded_bytes = 0, nulls = 0;
  std::array<size_t, kNumEncodings> chunks_by_encoding{};
};

// Output format. prepare() runs concurrently on worker threads (one call per
// column per row group); open/write_row_group/close run on the driver thread,
// with row groups delivered in input order.
class Sink {
 public:
  virtual ~Sink() = default;
  virtual void open(const std::string& path, const Schema& schema) = 0;
  virtual std::unique_ptr<PreparedColumn> prepare(size_t column, Column&& data) = 0;
  virtual void write_row_group(uint64_t rows, std::vector<std::unique_ptr<PreparedColumn>>& columns) = 0;
  virtual uint64_t close() = 0;  // returns bytes written
  virtual std::vector<ColumnReport> report() const { return {}; }
};

std::unique_ptr<Sink> make_pcc_sink(std::optional<Encoding> force = std::nullopt);

struct ConvertOptions {
  InputFormat input = InputFormat::Auto;
  char delimiter = ',';
  size_t threads = 0;                     // 0 = hardware concurrency
  size_t chunk_bytes = size_t(4) << 20;   // parse granularity
  size_t row_group_bytes = size_t(64) << 20;
  size_t infer_rows = 1000;
  std::vector<std::pair<std::string, Type>> type_overrides;
};

struct ConvertStats {
  InputFormat input_format = InputFormat::Csv;
  Schema schema;
  uint64_t input_bytes = 0, output_bytes = 0, rows = 0;
  size_t chunks = 0, row_groups = 0, threads = 0;
  double seconds = 0;          // wall time, including mmap, inference and close
  double parse_cpu = 0;        // summed over workers
  double prepare_cpu = 0;      // merge + encode, summed over workers
  double write_seconds = 0;    // driver thread inside Sink::write_row_group
};

ConvertStats convert_file(const std::string& input, const std::string& output, Sink& sink,
                          const ConvertOptions& opt);

// Read-only memory map of a whole file (POSIX).
class MappedFile {
 public:
  explicit MappedFile(const std::string& path);
  ~MappedFile();
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;
  const char* data() const { return data_; }
  size_t size() const { return size_; }

 private:
  const char* data_ = nullptr;
  size_t size_ = 0;
};

InputFormat detect_format(const std::string& path, const char* data, size_t size);
size_t resolve_threads(size_t requested);

// Re-parses `input` single-threaded with the decoded table's types and compares
// every value and null. Returns an empty string when they match.
std::string compare_with_input(const std::string& input, const ConvertOptions& opt, const Table& decoded);

}  // namespace pcc
