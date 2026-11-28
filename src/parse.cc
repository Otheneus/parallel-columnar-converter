#include "pcc/parse.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

namespace pcc {

namespace {

[[noreturn]] void fail_at(size_t offset, const std::string& msg) {
  throw ParseError("parse error near byte " + std::to_string(offset) + ": " + msg);
}

inline bool is_digit(char c) { return c >= '0' && c <= '9'; }

inline int digits(const char* p, int n, bool& ok) {
  int v = 0;
  for (int i = 0; i < n; ++i) {
    if (!is_digit(p[i])) {
      ok = false;
      return 0;
    }
    v = v * 10 + (p[i] - '0');
  }
  return v;
}

bool is_leap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

unsigned days_in_month(int64_t y, unsigned m) {
  static const unsigned t[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return (m == 2 && is_leap(y)) ? 29 : t[m - 1];
}

void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = unsigned(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = int64_t(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp < 10 ? mp + 3 : mp - 9;
  y += (m <= 2);
}

int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
  return q;
}

// ---- value conversion -------------------------------------------------------

inline void append_value(Column& c, std::string_view t, bool is_null, size_t off) {
  if (is_null) {
    c.append_null();
    return;
  }
  switch (c.type) {
    case Type::String: c.append_str(t); return;
    case Type::Int64: {
      if (t.empty()) return c.append_null();
      int64_t v;
      if (!parse_int(t, v)) fail_at(off, "cannot parse '" + std::string(t) + "' as int64");
      c.append_int(v);
      return;
    }
    case Type::Float64: {
      if (t.empty()) return c.append_null();
      double v;
      if (!parse_double(t, v)) fail_at(off, "cannot parse '" + std::string(t) + "' as float64");
      c.append_double(v);
      return;
    }
    case Type::Timestamp: {
      if (t.empty()) return c.append_null();
      int64_t v;
      if (!parse_timestamp(t, v)) fail_at(off, "cannot parse '" + std::string(t) + "' as timestamp");
      c.append_int(v);
      return;
    }
  }
}

// ---- CSV --------------------------------------------------------------------

// Calls on(text, quoted) for each field of the line [f, le) (no line terminator).
template <class F>
void for_each_csv_field(const char* f, const char* le, char delim, std::string& scratch, size_t off,
                        F&& on) {
  while (true) {
    const char* next;
    if (f < le && *f == '"') {
      const char* q = f + 1;
      bool escaped = false;
      while (true) {
        q = static_cast<const char*>(std::memchr(q, '"', size_t(le - q)));
        if (!q) fail_at(off, "unterminated quoted field (embedded newlines are not supported)");
        if (q + 1 < le && q[1] == '"') {
          escaped = true;
          q += 2;
          continue;
        }
        break;
      }
      std::string_view text;
      if (escaped) {
        scratch.clear();
        for (const char* s = f + 1; s < q; ++s) {
          scratch.push_back(*s);
          if (*s == '"') ++s;
        }
        text = scratch;
      } else {
        text = std::string_view(f + 1, size_t(q - f - 1));
      }
      next = q + 1;
      if (next < le && *next != delim) fail_at(off, "unexpected character after closing quote");
      on(text, true);
    } else {
      const char* d = static_cast<const char*>(std::memchr(f, delim, size_t(le - f)));
      next = d ? d : le;
      on(std::string_view(f, size_t(next - f)), false);
    }
    if (next >= le) return;
    f = next + 1;
  }
}

// Calls on(line_begin, line_end_without_terminator, next_line) for every line.
template <class F>
void for_each_line(const char* p, const char* end, F&& on) {
  while (p < end) {
    const char* nl = static_cast<const char*>(std::memchr(p, '\n', size_t(end - p)));
    const char* eol = nl ? nl : end;
    const char* le = eol;
    if (le > p && le[-1] == '\r') --le;
    const char* next = nl ? nl + 1 : end;
    if (!on(p, le)) return;
    p = next;
  }
}

void parse_csv(const char* begin, const char* end, size_t base, std::vector<Column>& cols, char delim) {
  std::string scratch;
  const size_t ncols = cols.size();
  for_each_line(begin, end, [&](const char* p, const char* le) {
    if (le == p) return true;  // blank line
    const size_t off = base + size_t(p - begin);
    size_t col = 0;
    for_each_csv_field(p, le, delim, scratch, off, [&](std::string_view t, bool quoted) {
      if (col >= ncols) fail_at(off, "too many fields (expected " + std::to_string(ncols) + ")");
      append_value(cols[col], t, !quoted && t.empty(), off);
      ++col;
    });
    if (col != ncols)
      fail_at(off, "expected " + std::to_string(ncols) + " fields, got " + std::to_string(col));
    return true;
  });
}

// ---- JSON Lines ---------------------------------------------------------------

enum class Kind { Text, JsonStr, JsonNum, JsonBool, Null };

inline void skip_ws(const char*& p, const char* le) {
  while (p < le && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
}

uint32_t hex4(const char*& p, const char* le, size_t off) {
  if (le - p < 4) fail_at(off, "truncated \\u escape");
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    char c = *p++;
    v <<= 4;
    if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
    else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
    else fail_at(off, "bad \\u escape");
  }
  return v;
}

void utf8_append(std::string& s, uint32_t cp) {
  if (cp < 0x80) {
    s.push_back(char(cp));
  } else if (cp < 0x800) {
    s.push_back(char(0xC0 | (cp >> 6)));
    s.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    s.push_back(char(0xE0 | (cp >> 12)));
    s.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    s.push_back(char(0x80 | (cp & 0x3F)));
  } else {
    s.push_back(char(0xF0 | (cp >> 18)));
    s.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
    s.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    s.push_back(char(0x80 | (cp & 0x3F)));
  }
}

// p points at the opening quote; on return p is just past the closing quote.
std::string_view json_string(const char*& p, const char* le, std::string& scratch, size_t off) {
  const char* s = ++p;
  while (p < le && *p != '"' && *p != '\\') ++p;
  if (p >= le) fail_at(off, "unterminated JSON string");
  if (*p == '"') {
    std::string_view v(s, size_t(p - s));
    ++p;
    return v;
  }
  scratch.assign(s, p);
  while (true) {
    if (p >= le) fail_at(off, "unterminated JSON string");
    char c = *p++;
    if (c == '"') break;
    if (c != '\\') {
      scratch.push_back(c);
      continue;
    }
    if (p >= le) fail_at(off, "unterminated JSON string");
    char e = *p++;
    switch (e) {
      case '"': case '\\': case '/': scratch.push_back(e); break;
      case 'b': scratch.push_back('\b'); break;
      case 'f': scratch.push_back('\f'); break;
      case 'n': scratch.push_back('\n'); break;
      case 'r': scratch.push_back('\r'); break;
      case 't': scratch.push_back('\t'); break;
      case 'u': {
        uint32_t cp = hex4(p, le, off);
        if (cp >= 0xD800 && cp < 0xDC00) {
          if (le - p < 6 || p[0] != '\\' || p[1] != 'u') fail_at(off, "unpaired surrogate");
          p += 2;
          uint32_t lo = hex4(p, le, off);
          if (lo < 0xDC00 || lo > 0xDFFF) fail_at(off, "unpaired surrogate");
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
          fail_at(off, "unpaired surrogate");
        }
        utf8_append(scratch, cp);
        break;
      }
      default: fail_at(off, "invalid escape in JSON string");
    }
  }
  return scratch;
}

// Calls on(key, value, kind) for each member of the flat JSON object on [p, le).
// Returns false for a blank line.
template <class F>
bool for_each_json_member(const char* p, const char* le, std::string& kscratch, std::string& vscratch,
                          size_t off, F&& on) {
  skip_ws(p, le);
  if (p == le) return false;
  if (*p != '{') fail_at(off, "expected '{' at start of JSON line");
  ++p;
  skip_ws(p, le);
  if (p < le && *p == '}') {
    ++p;
  } else {
    while (true) {
      skip_ws(p, le);
      if (p >= le || *p != '"') fail_at(off, "expected a quoted key");
      std::string_view key = json_string(p, le, kscratch, off);
      skip_ws(p, le);
      if (p >= le || *p != ':') fail_at(off, "expected ':'");
      ++p;
      skip_ws(p, le);
      if (p >= le) fail_at(off, "missing value");
      std::string_view val;
      Kind kind;
      const char c = *p;
      if (c == '"') {
        val = json_string(p, le, vscratch, off);
        kind = Kind::JsonStr;
      } else if (c == '{' || c == '[') {
        fail_at(off, "nested objects/arrays are not supported");
      } else {
        const char* s = p;
        while (p < le && *p != ',' && *p != '}' && *p != ' ' && *p != '\t' && *p != '\r') ++p;
        val = std::string_view(s, size_t(p - s));
        if (val.empty()) fail_at(off, "missing value");
        if (val == "null") kind = Kind::Null;
        else if (val == "true") val = "1", kind = Kind::JsonBool;
        else if (val == "false") val = "0", kind = Kind::JsonBool;
        else kind = Kind::JsonNum;
      }
      on(key, val, kind);
      skip_ws(p, le);
      if (p < le && *p == ',') {
        ++p;
        continue;
      }
      if (p < le && *p == '}') {
        ++p;
        break;
      }
      fail_at(off, "expected ',' or '}'");
    }
  }
  skip_ws(p, le);
  if (p != le) fail_at(off, "trailing characters after JSON object");
  return true;
}

void parse_jsonl(const char* begin, const char* end, size_t base, const Schema& schema,
                 std::vector<Column>& cols) {
  std::string ks, vs;
  const size_t ncols = cols.size();
  std::vector<uint64_t> seen(ncols, 0);
  uint64_t row = 0;
  for_each_line(begin, end, [&](const char* p, const char* le) {
    const size_t off = base + size_t(p - begin);
    const uint64_t this_row = row + 1;
    size_t expect = 0;
    bool any = for_each_json_member(p, le, ks, vs, off, [&](std::string_view key, std::string_view val, Kind kind) {
      size_t col = ncols;
      if (expect < ncols && schema[expect].name == key) {
        col = expect;
      } else {
        for (size_t i = 0; i < ncols; ++i)
          if (schema[i].name == key) {
            col = i;
            break;
          }
      }
      if (col == ncols) return;  // key not in schema: ignored
      if (seen[col] == this_row) fail_at(off, "duplicate key '" + std::string(key) + "'");
      seen[col] = this_row;
      append_value(cols[col], val, kind == Kind::Null, off);
      expect = col + 1;
    });
    if (!any) return true;
    row = this_row;
    for (size_t c = 0; c < ncols; ++c)
      if (seen[c] != row) cols[c].append_null();
    return true;
  });
}

// ---- inference ----------------------------------------------------------------

struct TypeGuess {
  bool any = false, can_int = true, can_float = true, can_ts = true;
  void observe(std::string_view t, Kind kind) {
    if (kind == Kind::Null || t.empty()) return;
    any = true;
    int64_t i;
    double d;
    if (kind == Kind::JsonStr) can_int = can_float = false;
    if (kind == Kind::JsonNum || kind == Kind::JsonBool) can_ts = false;
    if (can_int && !parse_int(t, i)) can_int = false;
    if (can_float && !parse_double(t, d)) can_float = false;
    if (can_ts && !parse_timestamp(t, i)) can_ts = false;
  }
  Type resolve() const {
    if (!any) return Type::String;
    if (can_int) return Type::Int64;
    if (can_float) return Type::Float64;
    if (can_ts) return Type::Timestamp;
    return Type::String;
  }
};

}  // namespace

// ---- public functions -------------------------------------------------------------

bool parse_int(std::string_view s, int64_t& out) {
  if (s.empty()) return false;
  auto r = std::from_chars(s.data(), s.data() + s.size(), out);
  return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

bool parse_double(std::string_view s, double& out) {
  if (s.empty()) return false;
  auto r = std::from_chars(s.data(), s.data() + s.size(), out);
  return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned mp = m > 2 ? m - 3 : m + 9;
  const unsigned doy = (153 * mp + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}

bool parse_timestamp(std::string_view s, int64_t& out) {
  const size_t n = s.size();
  if (n < 10) return false;
  const char* p = s.data();
  if (p[4] != '-' || p[7] != '-') return false;
  bool ok = true;
  const int y = digits(p, 4, ok), mo = digits(p + 5, 2, ok), d = digits(p + 8, 2, ok);
  if (!ok || mo < 1 || mo > 12 || d < 1 || unsigned(d) > days_in_month(y, unsigned(mo))) return false;
  int64_t us = 0;
  if (n > 10) {
    if (n < 19 || (p[10] != ' ' && p[10] != 'T') || p[13] != ':' || p[16] != ':') return false;
    const int h = digits(p + 11, 2, ok), mi = digits(p + 14, 2, ok), se = digits(p + 17, 2, ok);
    if (!ok || h > 23 || mi > 59 || se > 59) return false;
    us = (int64_t(h) * 3600 + mi * 60 + se) * 1000000;
    size_t i = 19;
    if (i < n && p[i] == '.') {
      ++i;
      const size_t start = i;
      int64_t frac = 0;
      while (i < n && is_digit(p[i])) {
        if (i - start >= 6) return false;
        frac = frac * 10 + (p[i] - '0');
        ++i;
      }
      const size_t nd = i - start;
      if (nd == 0) return false;
      for (size_t k = nd; k < 6; ++k) frac *= 10;
      us += frac;
    }
    if (i < n && p[i] == 'Z') ++i;
    if (i != n) return false;
  }
  out = days_from_civil(y, unsigned(mo), unsigned(d)) * 86400000000LL + us;
  return true;
}

std::string format_timestamp(int64_t us) {
  const int64_t day_us = 86400000000LL;
  const int64_t days = floor_div(us, day_us);
  int64_t rem = us - days * day_us;
  int64_t y;
  unsigned m, d;
  civil_from_days(days, y, m, d);
  const int64_t frac = rem % 1000000;
  rem /= 1000000;
  char buf[48];
  int len = std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u %02d:%02d:%02d", (long long)y, m, d,
                          int(rem / 3600), int(rem / 60 % 60), int(rem % 60));
  if (frac % 1000 == 0 && frac != 0)
    len += std::snprintf(buf + len, sizeof buf - size_t(len), ".%03lld", (long long)(frac / 1000));
  else if (frac != 0)
    len += std::snprintf(buf + len, sizeof buf - size_t(len), ".%06lld", (long long)frac);
  return std::string(buf, size_t(len));
}

std::vector<std::pair<size_t, size_t>> split_chunks(const char* data, size_t size, size_t start,
                                                    size_t target) {
  std::vector<std::pair<size_t, size_t>> out;
  if (target == 0) target = 1;
  size_t pos = start;
  while (pos < size) {
    size_t e = pos + target;
    if (e >= size) {
      e = size;
    } else {
      const void* nl = std::memchr(data + e, '\n', size - e);
      e = nl ? size_t(static_cast<const char*>(nl) - data) + 1 : size;
    }
    out.emplace_back(pos, e);
    pos = e;
  }
  return out;
}

InferResult infer_schema(const char* data, size_t size, const ParseOptions& opt, size_t sample_rows) {
  InferResult r;
  const char* end = data + size;
  std::vector<std::string> names;
  std::vector<TypeGuess> guesses;
  size_t rows = 0;
  const char* sample_begin = data;
  const char* sample_end = data;

  if (opt.format == InputFormat::Csv) {
    // header
    const char* nl = static_cast<const char*>(std::memchr(data, '\n', size));
    const char* eol = nl ? nl : end;
    const char* le = (eol > data && eol[-1] == '\r') ? eol - 1 : eol;
    std::string scratch;
    if (size > 0) {
      for_each_csv_field(data, le, opt.delimiter, scratch, 0,
                         [&](std::string_view t, bool) { names.emplace_back(t); });
    }
    r.data_start = nl ? size_t(nl - data) + 1 : size;
    guesses.resize(names.size());
    sample_begin = sample_end = data + r.data_start;
    for_each_line(sample_begin, end, [&](const char* p, const char* le2) {
      if (rows >= sample_rows) return false;
      sample_end = le2;
      if (le2 == p) return true;
      const size_t off = size_t(p - data);
      size_t col = 0;
      for_each_csv_field(p, le2, opt.delimiter, scratch, off, [&](std::string_view t, bool) {
        if (col < guesses.size()) guesses[col].observe(t, Kind::Text);
        ++col;
      });
      if (col != names.size())
        fail_at(off, "expected " + std::to_string(names.size()) + " fields, got " + std::to_string(col));
      ++rows;
      return true;
    });
  } else {
    r.data_start = 0;
    std::string ks, vs;
    for_each_line(data, end, [&](const char* p, const char* le) {
      if (rows >= sample_rows) return false;
      sample_end = le;
      const size_t off = size_t(p - data);
      bool any = for_each_json_member(p, le, ks, vs, off, [&](std::string_view key, std::string_view val, Kind kind) {
        size_t i = 0;
        while (i < names.size() && names[i] != key) ++i;
        if (i == names.size()) {
          names.emplace_back(key);
          guesses.emplace_back();
        }
        guesses[i].observe(val, kind);
      });
      if (any) ++rows;
      return true;
    });
  }

  for (size_t i = 0; i < names.size(); ++i) {
    std::string name = names[i];
    if (name.empty()) name = "col_" + std::to_string(i);
    r.schema.push_back({name, guesses[i].resolve()});
  }
  if (rows > 0) r.avg_row_bytes = double(sample_end - sample_begin) / double(rows);
  return r;
}

std::vector<Column> parse_chunk(const char* begin, const char* end, size_t base_offset, const Schema& schema,
                                const ParseOptions& opt) {
  std::vector<Column> cols;
  cols.reserve(schema.size());
  const size_t est_rows = size_t(end - begin) / std::max<size_t>(opt.row_bytes_hint, 1) + 16;
  for (const Field& f : schema) {
    cols.emplace_back(f.type);
    cols.back().reserve(est_rows, f.type == Type::String ? size_t(end - begin) / (schema.size() + 1) : 0);
  }
  if (opt.format == InputFormat::JsonLines)
    parse_jsonl(begin, end, base_offset, schema, cols);
  else
    parse_csv(begin, end, base_offset, cols, opt.delimiter);
  return cols;
}

}  // namespace pcc
