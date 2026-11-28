// The .pcc container: "PCC1" u8 version | column chunks ... | footer | u64 footer_len | "PCC1"
//
// Footer (varints unless noted): ncols, (name, u8 type)*, nrowgroups,
//   per row group: rows, per column: offset, size, u8 encoding, plain_bytes, null_count
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "pcc/column.h"
#include "pcc/encoding.h"

namespace pcc {

struct ColumnChunkMeta {
  uint64_t offset = 0, size = 0, plain_bytes = 0, null_count = 0;
  Encoding encoding = Encoding::Plain;
};

struct RowGroupMeta {
  uint64_t rows = 0;
  std::vector<ColumnChunkMeta> columns;
};

struct FileMeta {
  Schema schema;
  std::vector<RowGroupMeta> row_groups;
  uint64_t rows() const;
};

class PccWriter {
 public:
  PccWriter() = default;
  PccWriter(const PccWriter&) = delete;
  PccWriter& operator=(const PccWriter&) = delete;
  ~PccWriter();

  void open(const std::string& path, const Schema& schema);
  void write_row_group(uint64_t rows, const std::vector<const EncodedColumn*>& columns);
  uint64_t close();  // returns the file size

 private:
  void write(const void* p, size_t n);
  std::FILE* f_ = nullptr;
  uint64_t offset_ = 0;
  FileMeta meta_;
};

// Reads a whole .pcc file into memory and decodes columns on demand.
class PccFile {
 public:
  explicit PccFile(const std::string& path);
  const FileMeta& meta() const { return meta_; }
  Column read_column(size_t row_group, size_t column) const;
  Table read_table() const;

 private:
  std::string data_;
  FileMeta meta_;
};

}  // namespace pcc
