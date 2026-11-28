#include "pcc/column.h"

#include <cstring>

namespace pcc {

const char* type_name(Type t) {
  switch (t) {
    case Type::Int64: return "int64";
    case Type::Float64: return "float64";
    case Type::String: return "string";
    case Type::Timestamp: return "timestamp";
  }
  return "?";
}

bool parse_type_name(std::string_view s, Type& out) {
  if (s == "int64" || s == "int") out = Type::Int64;
  else if (s == "float64" || s == "double" || s == "float") out = Type::Float64;
  else if (s == "string" || s == "str") out = Type::String;
  else if (s == "timestamp" || s == "ts") out = Type::Timestamp;
  else return false;
  return true;
}

size_t Column::size() const {
  switch (type) {
    case Type::Int64:
    case Type::Timestamp: return i64.size();
    case Type::Float64: return f64.size();
    case Type::String: return offsets.size() - 1;
  }
  return 0;
}

void Column::append_null() {
  const size_t n = size();
  if (valid.empty()) valid.assign(n, 1);
  switch (type) {
    case Type::Int64:
    case Type::Timestamp: i64.push_back(n ? i64.back() : 0); break;
    case Type::Float64: f64.push_back(n ? f64.back() : 0.0); break;
    case Type::String: offsets.push_back(bytes.size()); break;
  }
  valid.push_back(0);
  ++null_count;
}

void Column::append_column(const Column& o) {
  const size_t n = size(), m = o.size();
  if (!valid.empty() || !o.valid.empty()) {
    if (valid.empty()) valid.assign(n, 1);
    if (o.valid.empty()) valid.insert(valid.end(), m, 1);
    else valid.insert(valid.end(), o.valid.begin(), o.valid.end());
  }
  null_count += o.null_count;
  switch (type) {
    case Type::Int64:
    case Type::Timestamp: i64.insert(i64.end(), o.i64.begin(), o.i64.end()); break;
    case Type::Float64: f64.insert(f64.end(), o.f64.begin(), o.f64.end()); break;
    case Type::String: {
      const uint64_t base = bytes.size();
      bytes.append(o.bytes);
      offsets.reserve(offsets.size() + m);
      for (size_t i = 1; i <= m; ++i) offsets.push_back(base + o.offsets[i]);
      break;
    }
  }
}

void Column::reserve(size_t rows, size_t string_bytes) {
  switch (type) {
    case Type::Int64:
    case Type::Timestamp: i64.reserve(rows); break;
    case Type::Float64: f64.reserve(rows); break;
    case Type::String:
      offsets.reserve(rows + 1);
      bytes.reserve(string_bytes);
      break;
  }
}

bool columns_equal(const Column& a, const Column& b, std::string* why) {
  auto fail = [&](const std::string& msg) {
    if (why) *why = msg;
    return false;
  };
  if (a.type != b.type) return fail("type mismatch");
  if (a.size() != b.size())
    return fail("row count " + std::to_string(a.size()) + " vs " + std::to_string(b.size()));
  const size_t n = a.size();
  for (size_t i = 0; i < n; ++i) {
    const bool va = a.is_valid(i), vb = b.is_valid(i);
    if (va != vb) return fail("null mismatch at row " + std::to_string(i));
    if (!va) continue;
    bool eq = true;
    switch (a.type) {
      case Type::Int64:
      case Type::Timestamp: eq = a.i64[i] == b.i64[i]; break;
      case Type::Float64: eq = std::memcmp(&a.f64[i], &b.f64[i], sizeof(double)) == 0; break;
      case Type::String: eq = a.str(i) == b.str(i); break;
    }
    if (!eq) return fail("value mismatch at row " + std::to_string(i));
  }
  return true;
}

}  // namespace pcc
