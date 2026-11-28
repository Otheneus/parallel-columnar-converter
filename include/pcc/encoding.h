// Per-column encodings and automatic selection.
//
// Serialized column chunk:
//   u8 encoding | u8 flags (bit0 = has validity bitmap) | varint rows
//   [validity bitmap, ceil(rows/8) bytes, LSB first] | payload
//
// Payloads (ints/timestamps written as zigzag varints unless noted):
//   PLAIN  int/ts/float: rows * 8 raw little-endian bytes; string: (varint len, bytes)*
//   RLE    varint runs, then (varint run_length, value)*  (float values: 8 raw bytes)
//   DICT   varint dict_size, dict values, u8 code_mode,
//          code_mode 0: u8 bit_width, bit-packed codes (LSB first)
//          code_mode 1: varint runs, (varint run_length, varint code)*
//   DELTA  (int/ts only) first value, then (v[i] - v[i-1])* as zigzag varints
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "pcc/column.h"

namespace pcc {

enum class Encoding : uint8_t { Plain = 0, Rle = 1, Dict = 2, Delta = 3 };
constexpr int kNumEncodings = 4;

const char* encoding_name(Encoding e);
bool parse_encoding_name(std::string_view s, Encoding& out);
bool encoding_supported(Type t, Encoding e);

struct EncodedColumn {
  Encoding encoding = Encoding::Plain;
  std::string bytes;        // full serialized chunk (header + payload)
  uint64_t plain_bytes = 0; // size the PLAIN payload would have had
  uint64_t null_count = 0;
};

// Encodes with the smallest of the applicable encodings, or with `force`.
// Size estimates are exact (one pass per candidate), so the choice is the true minimum.
EncodedColumn encode_column(const Column& c, std::optional<Encoding> force = std::nullopt);

Column decode_column(Type type, const uint8_t* data, size_t size, Encoding* encoding_out = nullptr);

}  // namespace pcc
