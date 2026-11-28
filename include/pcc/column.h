// In-memory column chunks and schemas.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pcc {

enum class Type : uint8_t { Int64 = 1, Float64 = 2, String = 3, Timestamp = 4 };

const char* type_name(Type t);
bool parse_type_name(std::string_view s, Type& out);

struct Field {
  std::string name;
  Type type;
};
using Schema = std::vector<Field>;

// One column of a chunk / row group. Int64 and Timestamp (microseconds since
// the Unix epoch, UTC) share `i64`; strings use Arrow-style offsets into `bytes`.
// Null slots hold a placeholder (the previous value for numbers, "" for
// strings) so that RLE and delta encodings are not disturbed by them.
struct Column {
  Type type = Type::String;
  std::vector<int64_t> i64;
  std::vector<double> f64;
  std::vector<uint64_t> offsets{0};
  std::string bytes;
  std::vector<uint8_t> valid;  // empty => no nulls; otherwise one byte per row
  size_t null_count = 0;

  Column() = default;
  explicit Column(Type t) : type(t) {}

  size_t size() const;
  bool is_valid(size_t i) const { return valid.empty() || valid[i]; }
  std::string_view str(size_t i) const {
    return std::string_view(bytes.data() + offsets[i], size_t(offsets[i + 1] - offsets[i]));
  }

  void append_int(int64_t v) {
    i64.push_back(v);
    if (!valid.empty()) valid.push_back(1);
  }
  void append_double(double v) {
    f64.push_back(v);
    if (!valid.empty()) valid.push_back(1);
  }
  void append_str(std::string_view s) {
    bytes.append(s.data(), s.size());
    offsets.push_back(bytes.size());
    if (!valid.empty()) valid.push_back(1);
  }
  void append_null();
  void append_column(const Column& other);
  void reserve(size_t rows, size_t string_bytes = 0);
};

struct Table {
  Schema schema;
  std::vector<Column> columns;
  size_t rows() const { return columns.empty() ? 0 : columns[0].size(); }
};

// Compares values and null masks (values in null slots are ignored; doubles
// are compared bit for bit). On mismatch returns false and describes it.
bool columns_equal(const Column& a, const Column& b, std::string* why);

}  // namespace pcc
