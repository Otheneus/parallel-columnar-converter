// Unit and round-trip tests (no external framework).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <unistd.h>

#include "pcc/converter.h"
#include "pcc/encoding.h"
#include "pcc/format.h"
#include "pcc/generate.h"
#include "pcc/parse.h"
#ifdef PCC_WITH_PARQUET
#include "pcc/parquet_io.h"
#endif

using namespace pcc;
namespace fs = std::filesystem;

static int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                                 \
  do {                                                                           \
    ++g_checks;                                                                  \
    if (!(c)) {                                                                  \
      ++g_failed;                                                                \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    }                                                                            \
  } while (0)
#define CHECK_THROWS(expr)                                                            \
  do {                                                                                \
    ++g_checks;                                                                       \
    bool thrown_ = false;                                                             \
    try {                                                                             \
      expr;                                                                           \
    } catch (const std::exception&) {                                                 \
      thrown_ = true;                                                                 \
    }                                                                                 \
    if (!thrown_) {                                                                   \
      ++g_failed;                                                                     \
      std::fprintf(stderr, "%s:%d: expected exception: %s\n", __FILE__, __LINE__, #expr); \
    }                                                                                 \
  } while (0)

struct TestCase {
  const char* name;
  void (*fn)();
};
static std::vector<TestCase>& registry() {
  static std::vector<TestCase> r;
  return r;
}
struct Reg {
  Reg(const char* n, void (*f)()) { registry().push_back({n, f}); }
};
#define TEST(name)                       \
  static void name();                    \
  static Reg reg_##name(#name, &name);   \
  static void name()

static fs::path tmp_dir() {
  static fs::path d = [] {
    fs::path p = fs::temp_directory_path() / ("pcc_tests_" + std::to_string(::getpid()));
    fs::create_directories(p);
    return p;
  }();
  return d;
}

static void write_file(const fs::path& p, const std::string& s) {
  std::ofstream o(p, std::ios::binary);
  o << s;
}

static std::string read_file(const fs::path& p) {
  std::ifstream i(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(i)), std::istreambuf_iterator<char>());
}

static std::vector<Column> parse_all(const std::string& text, InputFormat fmt, Schema* schema_out = nullptr) {
  ParseOptions po;
  po.format = fmt;
  InferResult inf = infer_schema(text.data(), text.size(), po, 1000);
  if (schema_out) *schema_out = inf.schema;
  return parse_chunk(text.data() + inf.data_start, text.data() + text.size(), inf.data_start, inf.schema, po);
}

// ---------------------------------------------------------------------------------

TEST(timestamps) {
  int64_t v = -1;
  CHECK(parse_timestamp("1970-01-01 00:00:00", v) && v == 0);
  CHECK(parse_timestamp("1970-01-02", v) && v == 86400000000LL);
  CHECK(parse_timestamp("2000-02-29T12:00:00.5Z", v));
  CHECK(format_timestamp(v) == "2000-02-29 12:00:00.500");
  CHECK(parse_timestamp("1969-12-31 23:59:59.999999", v) && v == -1);
  CHECK(format_timestamp(-1) == "1969-12-31 23:59:59.999999");
  CHECK(!parse_timestamp("2026-02-29", v));
  CHECK(!parse_timestamp("2026-13-01", v));
  CHECK(!parse_timestamp("2026-01-01 24:00:00", v));
  CHECK(!parse_timestamp("2026-01-01 00:00:00.1234567", v));
  CHECK(!parse_timestamp("hello world", v));
  std::mt19937_64 rng(1);
  for (int i = 0; i < 2000; ++i) {
    const int64_t us = int64_t(rng() % 8000000000000000ULL) - 2000000000000000LL;
    int64_t back;
    CHECK(parse_timestamp(format_timestamp(us), back) && back == us);
  }
}

TEST(csv_fields_and_quotes) {
  const std::string csv =
      "a,b,c\r\n"
      "1,\"x,y\",\"say \"\"hi\"\"\"\r\n"
      "\r\n"
      "2,,\"\"\n"
      "3,plain,last";
  Schema s;
  auto cols = parse_all(csv, InputFormat::Csv, &s);
  CHECK(s.size() == 3 && s[0].name == "a" && s[0].type == Type::Int64 && s[1].type == Type::String);
  CHECK(cols[0].size() == 3);
  CHECK(cols[1].str(0) == "x,y");
  CHECK(cols[2].str(0) == "say \"hi\"");
  CHECK(!cols[1].is_valid(1));                       // unquoted empty -> null
  CHECK(cols[2].is_valid(1) && cols[2].str(1).empty());  // quoted empty -> ""
  CHECK(cols[2].str(2) == "last");
  CHECK(cols[1].null_count == 1);
}

TEST(csv_errors) {
  Schema s{{"a", Type::Int64}, {"b", Type::Int64}};
  ParseOptions po;
  const std::string too_many = "1,2,3\n", too_few = "1\n", bad_int = "1,x\n", bad_quote = "1,\"abc\n";
  CHECK_THROWS(parse_chunk(too_many.data(), too_many.data() + too_many.size(), 0, s, po));
  CHECK_THROWS(parse_chunk(too_few.data(), too_few.data() + too_few.size(), 0, s, po));
  CHECK_THROWS(parse_chunk(bad_int.data(), bad_int.data() + bad_int.size(), 0, s, po));
  CHECK_THROWS(parse_chunk(bad_quote.data(), bad_quote.data() + bad_quote.size(), 0, s, po));
}

TEST(schema_inference) {
  const std::string csv =
      "i,f,t,s,mixed,empty\n"
      "1,1.5,2026-01-01 10:00:00,abc,1,\n"
      "-7,2,2026-01-02,def,x,\n"
      ",1e3,,ghi,2.5,\n";
  Schema s;
  auto cols = parse_all(csv, InputFormat::Csv, &s);
  CHECK(s[0].type == Type::Int64);
  CHECK(s[1].type == Type::Float64);
  CHECK(s[2].type == Type::Timestamp);
  CHECK(s[3].type == Type::String);
  CHECK(s[4].type == Type::String);
  CHECK(s[5].type == Type::String);
  CHECK(cols[0].null_count == 1 && cols[1].f64[2] == 1000.0);
}

TEST(jsonl_parsing) {
  const std::string js =
      "{\"a\": 1, \"s\": \"caf\\u00e9 \\\"q\\\"\", \"b\": true, \"f\": 1.25}\n"
      "\n"
      "{\"s\":\"\\ud83d\\ude00\",\"a\":2,\"f\":null,\"extra\":5}\n"
      "{\"a\":3}\n";
  Schema s;
  auto cols = parse_all(js, InputFormat::JsonLines, &s);
  CHECK(s.size() == 5);
  CHECK(s[0].name == "a" && s[0].type == Type::Int64);
  CHECK(s[1].name == "s" && s[1].type == Type::String);
  CHECK(s[2].name == "b" && s[2].type == Type::Int64);
  CHECK(s[3].name == "f" && s[3].type == Type::Float64);
  CHECK(cols[0].size() == 3 && cols[0].i64[2] == 3);
  CHECK(cols[1].str(0) == "caf\xc3\xa9 \"q\"");
  CHECK(cols[1].str(1) == "\xf0\x9f\x98\x80");
  CHECK(!cols[1].is_valid(2));
  CHECK(cols[2].i64[0] == 1 && !cols[2].is_valid(1));
  CHECK(!cols[3].is_valid(1) && !cols[3].is_valid(2));
  CHECK(cols[4].i64[1] == 5 && !cols[4].is_valid(0));
  ParseOptions po;
  po.format = InputFormat::JsonLines;
  const std::string dup = "{\"a\":1,\"a\":2}\n", nested = "{\"a\":[1]}\n";
  Schema sa{{"a", Type::Int64}};
  CHECK_THROWS(parse_chunk(dup.data(), dup.data() + dup.size(), 0, sa, po));
  CHECK_THROWS(parse_chunk(nested.data(), nested.data() + nested.size(), 0, sa, po));
}

TEST(chunk_splitting) {
  std::mt19937_64 rng(7);
  std::string text;
  for (int i = 0; i < 5000; ++i) text += std::string(rng() % 40, 'x') + "\n";
  text += "tail-without-newline";
  for (size_t target : {1, 7, 100, 4096, 1 << 20}) {
    auto chunks = split_chunks(text.data(), text.size(), 3, target);
    CHECK(!chunks.empty() && chunks.front().first == 3 && chunks.back().second == text.size());
    for (size_t k = 0; k < chunks.size(); ++k) {
      if (k) CHECK(chunks[k].first == chunks[k - 1].second);
      if (k + 1 < chunks.size()) CHECK(text[chunks[k].second - 1] == '\n');
    }
  }
}

static Column make_column(Type t, int pattern, size_t n, bool nulls, std::mt19937_64& rng) {
  Column c(t);
  static const char* words[] = {"alpha", "beta", "gamma", "delta", "", "epsilon-long-value"};
  int64_t acc = 1700000000000000LL;
  for (size_t i = 0; i < n; ++i) {
    if (nulls && rng() % 5 == 0) {
      c.append_null();
      continue;
    }
    uint64_t r = rng();
    switch (pattern) {
      case 0: r = 42; break;                     // constant
      case 1: r = (i / 37) % 5; break;           // long runs
      case 2: r = r % 6; break;                  // low cardinality
      case 3: break;                             // random
      case 4: acc += int64_t(r % 1000); r = uint64_t(acc); break;  // sorted, small deltas
    }
    switch (t) {
      case Type::Int64:
      case Type::Timestamp: c.append_int(pattern == 3 ? int64_t(r) : int64_t(r) - (pattern == 4 ? 0 : 2)); break;
      case Type::Float64: {
        double d = pattern == 3 ? double(int64_t(r)) / 3.0 : double(int64_t(r)) * 0.25;
        if (i == 5) d = -0.0;
        if (i == 6) d = std::nan("");
        c.append_double(d);
        break;
      }
      case Type::String:
        c.append_str(pattern == 3 ? std::to_string(r) : std::string(words[r % 6]) + (pattern == 4 ? std::to_string(r) : ""));
        break;
    }
  }
  return c;
}

TEST(encoding_roundtrip) {
  std::mt19937_64 rng(3);
  for (Type t : {Type::Int64, Type::Float64, Type::String, Type::Timestamp})
    for (int pattern = 0; pattern < 5; ++pattern)
      for (size_t n : {size_t(0), size_t(1), size_t(7), size_t(1000), size_t(20000)})
        for (bool nulls : {false, true}) {
          Column c = make_column(t, pattern, n, nulls, rng);
          std::vector<std::optional<Encoding>> encs = {std::nullopt};
          for (int e = 0; e < kNumEncodings; ++e)
            if (encoding_supported(t, Encoding(e))) encs.push_back(Encoding(e));
          for (auto e : encs) {
            EncodedColumn ec = encode_column(c, e);
            if (e) CHECK(ec.encoding == *e);
            Encoding got;
            Column d = decode_column(t, reinterpret_cast<const uint8_t*>(ec.bytes.data()), ec.bytes.size(), &got);
            std::string why;
            const bool ok = columns_equal(c, d, &why);
            CHECK(ok);
            if (!ok)
              std::fprintf(stderr, "  type=%s pattern=%d n=%zu nulls=%d enc=%s: %s\n", type_name(t), pattern, n,
                           int(nulls), encoding_name(ec.encoding), why.c_str());
            CHECK(got == ec.encoding && d.null_count == c.null_count);
          }
        }
  CHECK_THROWS(encode_column(Column(Type::String), Encoding::Delta));
}

TEST(automatic_selection) {
  std::mt19937_64 rng(5);
  Column constant(Type::Int64), lowcard(Type::String), sorted(Type::Timestamp), random(Type::Float64);
  int64_t ts = 1767225600000000LL;
  static const char* devs[] = {"mobile", "desktop", "tablet"};
  for (int i = 0; i < 100000; ++i) {
    constant.append_int(7);
    lowcard.append_str(devs[rng() % 3]);
    ts += int64_t(rng() % 20000);
    sorted.append_int(ts);
    random.append_double(double(rng()) * 1e-3);
  }
  Column runs(Type::Int64);
  for (int i = 0; i < 100000; ++i) runs.append_int(1000000000000LL + i / 5000);
  CHECK(encode_column(runs).encoding == Encoding::Rle);
  const Encoding ce = encode_column(constant).encoding;  // RLE and DICT tie at a few bytes
  CHECK(ce == Encoding::Rle || ce == Encoding::Dict);
  CHECK(encode_column(lowcard).encoding == Encoding::Dict);
  CHECK(encode_column(sorted).encoding == Encoding::Delta);
  CHECK(encode_column(random).encoding == Encoding::Plain);
  CHECK(encode_column(constant).bytes.size() < 32);
  CHECK(encode_column(lowcard).bytes.size() < 100000 / 4 + 64);  // 2-bit codes
}

TEST(corrupt_input_is_rejected) {
  std::mt19937_64 rng(9);
  Column c = make_column(Type::String, 2, 5000, true, rng);
  for (int e = 0; e < 3; ++e) {
    EncodedColumn ec = encode_column(c, Encoding(e));
    for (size_t cut : {size_t(1), size_t(3), ec.bytes.size() / 2, ec.bytes.size() - 1}) {
      CHECK_THROWS(decode_column(Type::String, reinterpret_cast<const uint8_t*>(ec.bytes.data()), cut));
    }
  }
  const fs::path p = tmp_dir() / "trunc.pcc";
  write_file(p, "PCC1\x01garbage");
  CHECK_THROWS(PccFile(p.string()));
}

static void end_to_end(bool jsonl) {
  const fs::path in = tmp_dir() / (jsonl ? "events.jsonl" : "events.csv");
  generate_events(in.string(), 30000, jsonl, 11);
  ConvertOptions opt;
  opt.chunk_bytes = 64 << 10;       // many chunks ...
  opt.row_group_bytes = 512 << 10;  // ... merged into several row groups
  std::string first;
  for (size_t threads : {1, 3, 8}) {
    opt.threads = threads;
    const fs::path out = tmp_dir() / ("out_" + std::to_string(threads) + ".pcc");
    auto sink = make_pcc_sink();
    ConvertStats st = convert_file(in.string(), out.string(), *sink, opt);
    CHECK(st.rows == 30000);
    CHECK(st.row_groups > 1 && st.chunks > st.row_groups);
    CHECK(st.output_bytes < st.input_bytes / 2);
    PccFile f(out.string());
    CHECK(f.meta().rows() == 30000 && f.meta().schema.size() == 14);
    const std::string err = compare_with_input(in.string(), ConvertOptions{}, f.read_table());
    CHECK(err.empty());
    if (!err.empty()) std::fprintf(stderr, "  %s\n", err.c_str());
    // output must not depend on the thread count
    const std::string bytes = read_file(out);
    if (first.empty()) first = bytes;
    else CHECK(bytes == first);
  }
  // inferred types of the generated dataset
  PccFile f((tmp_dir() / "out_1.pcc").string());
  const Schema& s = f.meta().schema;
  CHECK(s[1].name == "ts" && s[1].type == Type::Timestamp);
  CHECK(s[9].name == "price" && s[9].type == Type::Float64);
  CHECK(s[10].name == "quantity" && s[10].type == Type::Int64);
  CHECK(s[4].name == "country" && s[4].type == Type::String);
}

TEST(end_to_end_csv) { end_to_end(false); }
TEST(end_to_end_jsonl) { end_to_end(true); }

TEST(forced_plain_is_larger) {
  const fs::path in = tmp_dir() / "events_small.csv";
  generate_events(in.string(), 20000, false, 3);
  ConvertOptions opt;
  opt.threads = 2;
  auto a = make_pcc_sink(), b = make_pcc_sink(Encoding::Plain);
  auto sa = convert_file(in.string(), (tmp_dir() / "auto.pcc").string(), *a, opt);
  auto sb = convert_file(in.string(), (tmp_dir() / "plain.pcc").string(), *b, opt);
  CHECK(sa.output_bytes * 2 < sb.output_bytes);
  CHECK(compare_with_input(in.string(), {}, PccFile((tmp_dir() / "plain.pcc").string()).read_table()).empty());
}

#ifdef PCC_WITH_PARQUET
TEST(parquet_roundtrip) {
  const fs::path in = tmp_dir() / "events_pq.csv";
  generate_events(in.string(), 25000, false, 5);
  ConvertOptions opt;
  opt.threads = 4;
  opt.chunk_bytes = 64 << 10;
  opt.row_group_bytes = 256 << 10;
  const fs::path out = tmp_dir() / "events.parquet";
  auto sink = make_parquet_sink("snappy", 4);
  ConvertStats st = convert_file(in.string(), out.string(), *sink, opt);
  CHECK(st.rows == 25000 && st.output_bytes > 0);
  Table t = read_parquet(out.string());
  CHECK(t.rows() == 25000);
  const std::string err = compare_with_input(in.string(), {}, t);
  CHECK(err.empty());
  if (!err.empty()) std::fprintf(stderr, "  %s\n", err.c_str());
}
#endif

int main(int argc, char** argv) {
  for (const TestCase& t : registry()) {
    if (argc > 1 && std::strstr(t.name, argv[1]) == nullptr) continue;
    const int before = g_failed;
    t.fn();
    std::printf("[%s] %s\n", g_failed == before ? " ok " : "FAIL", t.name);
  }
  std::error_code ec;
  fs::remove_all(tmp_dir(), ec);
  std::printf("%d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
