// Text parsing: CSV and JSON Lines chunks, value conversion, schema inference.
#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pcc/column.h"

namespace pcc {

enum class InputFormat { Auto, Csv, JsonLines };

struct ParseOptions {
  InputFormat format = InputFormat::Csv;
  char delimiter = ',';
  size_t row_bytes_hint = 64;  // used to pre-size column buffers
};

class ParseError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

bool parse_int(std::string_view s, int64_t& out);
bool parse_double(std::string_view s, double& out);
// Accepts YYYY-MM-DD, or YYYY-MM-DD[ T]HH:MM:SS[.f{1,6}][Z]; returns UTC micros.
bool parse_timestamp(std::string_view s, int64_t& micros);
// Formats as "YYYY-MM-DD HH:MM:SS" plus ".mmm" or ".uuuuuu" when needed.
std::string format_timestamp(int64_t micros);
int64_t days_from_civil(int64_t y, unsigned m, unsigned d);

// Splits [start, size) into pieces of about `target` bytes, each ending just
// after a '\n' (the last piece may end at EOF without one).
std::vector<std::pair<size_t, size_t>> split_chunks(const char* data, size_t size, size_t start,
                                                    size_t target);

struct InferResult {
  Schema schema;
  size_t data_start = 0;  // first byte after the CSV header (0 for JSON Lines)
  double avg_row_bytes = 64;
};
// CSV: the first line is the header. JSON Lines: keys in first-seen order.
// Types are guessed from up to `sample_rows` rows: int64 > float64 > timestamp > string.
InferResult infer_schema(const char* data, size_t size, const ParseOptions& opt, size_t sample_rows);

// Parses the rows in [begin, end) into one column per schema field.
// `base_offset` is the byte offset of `begin` in the file (for error messages).
std::vector<Column> parse_chunk(const char* begin, const char* end, size_t base_offset,
                                const Schema& schema, const ParseOptions& opt);

}  // namespace pcc
