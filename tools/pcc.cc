// pcc: command-line front end.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "pcc/converter.h"
#include "pcc/format.h"
#include "pcc/generate.h"
#include "pcc/parse.h"
#ifdef PCC_WITH_PARQUET
#include "pcc/parquet_io.h"
#endif

using namespace pcc;

namespace {

[[noreturn]] void usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  pcc convert <input.csv|.jsonl> -o <out.pcc|out.parquet> [options]\n"
               "      --threads N        worker threads (default: all cores)\n"
               "      --input csv|jsonl  input format (default: by extension / content)\n"
               "      --format pcc|parquet  output format (default: by extension)\n"
               "      --chunk-mb N       parse chunk size in MiB (default 4)\n"
               "      --rowgroup-mb N    row group size in MiB of input (default 64)\n"
               "      --type col=TYPE    override inferred type (int64|float64|string|timestamp)\n"
               "      --encoding E       force plain|rle|dict|delta for every column (pcc only)\n"
               "      --compression C    parquet codec snappy|zstd|none (default snappy)\n"
               "      --infer-rows N     rows sampled for type inference (default 1000)\n"
               "      --delimiter C      CSV delimiter (default ,)\n"
               "      --json             print stats as one JSON line\n"
               "  pcc info <file.pcc>\n"
               "  pcc cat <file.pcc> [--limit N]       decode back to CSV on stdout\n"
               "  pcc verify <input> <file.pcc|file.parquet>   full round-trip check\n"
               "  pcc gen <rows> -o <path> [--jsonl] [--seed S]   synthetic events dataset\n");
  std::exit(2);
}

bool ends_with(const std::string& s, const char* suf) {
  const size_t n = std::strlen(suf);
  return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

bool is_parquet_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  char m[4] = {};
  in.read(m, 4);
  return std::memcmp(m, "PAR1", 4) == 0;
}

Table load_table(const std::string& path) {
  if (is_parquet_file(path)) {
#ifdef PCC_WITH_PARQUET
    return read_parquet(path);
#else
    throw std::runtime_error("this build has no Parquet support (configure with -DPCC_WITH_PARQUET=ON)");
#endif
  }
  return PccFile(path).read_table();
}

void csv_field(std::string& o, std::string_view s) {
  if (s.find_first_of(",\"\n\r") == std::string_view::npos) {
    o.append(s);
    return;
  }
  o.push_back('"');
  for (char c : s) {
    if (c == '"') o.push_back('"');
    o.push_back(c);
  }
  o.push_back('"');
}

int cmd_convert(int argc, char** argv) {
  if (argc < 1) usage();
  std::string input = argv[0], output, format, compression = "snappy";
  ConvertOptions opt;
  std::optional<Encoding> force;
  bool json = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) usage();
      return argv[++i];
    };
    if (a == "-o") output = next();
    else if (a == "--threads") opt.threads = std::stoul(next());
    else if (a == "--chunk-mb") opt.chunk_bytes = size_t(std::stod(next()) * (1 << 20));
    else if (a == "--rowgroup-mb") opt.row_group_bytes = size_t(std::stod(next()) * (1 << 20));
    else if (a == "--infer-rows") opt.infer_rows = std::stoul(next());
    else if (a == "--format") format = next();
    else if (a == "--compression") compression = next();
    else if (a == "--json") json = true;
    else if (a == "--delimiter") {
      std::string d = next();
      opt.delimiter = d == "\\t" ? '\t' : d.at(0);
    } else if (a == "--input") {
      std::string f = next();
      if (f == "csv") opt.input = InputFormat::Csv;
      else if (f == "jsonl" || f == "json") opt.input = InputFormat::JsonLines;
      else usage();
    } else if (a == "--type") {
      std::string spec = next();
      const auto eq = spec.find('=');
      Type t;
      if (eq == std::string::npos || !parse_type_name(spec.substr(eq + 1), t)) usage();
      opt.type_overrides.emplace_back(spec.substr(0, eq), t);
    } else if (a == "--encoding") {
      Encoding e;
      if (!parse_encoding_name(next(), e)) usage();
      force = e;
    } else usage();
  }
  if (output.empty()) usage();
  if (format.empty()) format = ends_with(output, ".parquet") ? "parquet" : "pcc";

  std::unique_ptr<Sink> sink;
  if (format == "pcc") {
    sink = make_pcc_sink(force);
  } else if (format == "parquet") {
#ifdef PCC_WITH_PARQUET
    sink = make_parquet_sink(compression, resolve_threads(opt.threads));
#else
    std::fprintf(stderr, "this build has no Parquet support (configure with -DPCC_WITH_PARQUET=ON)\n");
    return 1;
#endif
  } else usage();

  ConvertStats st = convert_file(input, output, *sink, opt);
  const double mb = double(st.input_bytes) / 1e6;
  if (json) {
    std::printf("{\"input_bytes\":%llu,\"output_bytes\":%llu,\"rows\":%llu,\"threads\":%zu,\"chunks\":%zu,"
                "\"row_groups\":%zu,\"seconds\":%.6f,\"mb_per_s\":%.2f,\"parse_cpu\":%.4f,\"prepare_cpu\":%.4f,"
                "\"write_seconds\":%.4f}\n",
                (unsigned long long)st.input_bytes, (unsigned long long)st.output_bytes, (unsigned long long)st.rows,
                st.threads, st.chunks, st.row_groups, st.seconds, mb / st.seconds, st.parse_cpu, st.prepare_cpu,
                st.write_seconds);
    return 0;
  }
  std::printf("%s -> %s (%s)\n", input.c_str(), output.c_str(), format.c_str());
  std::printf("rows %llu, %zu columns, %zu chunks, %zu row groups, %zu threads\n", (unsigned long long)st.rows,
              st.schema.size(), st.chunks, st.row_groups, st.threads);
  std::printf("input %.1f MB, output %.1f MB (%.1f%% of input)\n", mb, double(st.output_bytes) / 1e6,
              100.0 * double(st.output_bytes) / double(st.input_bytes ? st.input_bytes : 1));
  std::printf("wall %.3f s, %.1f MB/s; cpu: parse %.2f s, encode %.2f s; write %.2f s\n", st.seconds,
              mb / st.seconds, st.parse_cpu, st.prepare_cpu, st.write_seconds);
  auto rep = sink->report();
  if (!rep.empty()) {
    std::printf("%-14s %-9s %12s %12s %7s  encodings (row groups)\n", "column", "type", "plain", "encoded", "ratio");
    for (const auto& r : rep) {
      std::string encs;
      for (int e = 0; e < kNumEncodings; ++e)
        if (r.chunks_by_encoding[size_t(e)])
          encs += std::string(encoding_name(Encoding(e))) + "x" + std::to_string(r.chunks_by_encoding[size_t(e)]) + " ";
      std::printf("%-14s %-9s %12llu %12llu %6.1f%%  %s\n", r.name.c_str(), type_name(r.type),
                  (unsigned long long)r.plain_bytes, (unsigned long long)r.encoded_bytes,
                  100.0 * double(r.encoded_bytes) / double(r.plain_bytes ? r.plain_bytes : 1), encs.c_str());
    }
  }
  return 0;
}

int cmd_info(int argc, char** argv) {
  if (argc < 1) usage();
  PccFile f(argv[0]);
  const FileMeta& m = f.meta();
  std::printf("rows %llu, row groups %zu\n", (unsigned long long)m.rows(), m.row_groups.size());
  std::printf("%-14s %-9s %12s %12s %8s  encodings\n", "column", "type", "plain", "encoded", "nulls");
  for (size_t c = 0; c < m.schema.size(); ++c) {
    uint64_t plain = 0, enc = 0, nulls = 0;
    size_t counts[kNumEncodings] = {};
    for (const auto& rg : m.row_groups) {
      plain += rg.columns[c].plain_bytes;
      enc += rg.columns[c].size;
      nulls += rg.columns[c].null_count;
      counts[size_t(rg.columns[c].encoding)]++;
    }
    std::string encs;
    for (int e = 0; e < kNumEncodings; ++e)
      if (counts[e]) encs += std::string(encoding_name(Encoding(e))) + "x" + std::to_string(counts[e]) + " ";
    std::printf("%-14s %-9s %12llu %12llu %8llu  %s\n", m.schema[c].name.c_str(), type_name(m.schema[c].type),
                (unsigned long long)plain, (unsigned long long)enc, (unsigned long long)nulls, encs.c_str());
  }
  return 0;
}

int cmd_cat(int argc, char** argv) {
  if (argc < 1) usage();
  uint64_t limit = UINT64_MAX;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--limit" && i + 1 < argc) limit = std::stoull(argv[++i]);
    else usage();
  }
  PccFile f(argv[0]);
  const FileMeta& m = f.meta();
  std::string o;
  for (size_t c = 0; c < m.schema.size(); ++c) {
    if (c) o.push_back(',');
    csv_field(o, m.schema[c].name);
  }
  o.push_back('\n');
  uint64_t printed = 0;
  for (size_t g = 0; g < m.row_groups.size() && printed < limit; ++g) {
    std::vector<Column> cols;
    for (size_t c = 0; c < m.schema.size(); ++c) cols.push_back(f.read_column(g, c));
    for (size_t r = 0; r < m.row_groups[g].rows && printed < limit; ++r, ++printed) {
      for (size_t c = 0; c < cols.size(); ++c) {
        if (c) o.push_back(',');
        const Column& col = cols[c];
        if (!col.is_valid(r)) continue;
        char buf[64];
        switch (col.type) {
          case Type::Int64: o += std::to_string(col.i64[r]); break;
          case Type::Float64: o.append(buf, size_t(std::snprintf(buf, sizeof buf, "%.17g", col.f64[r]))); break;
          case Type::Timestamp: o += format_timestamp(col.i64[r]); break;
          case Type::String: {
            std::string_view s = col.str(r);
            if (s.empty()) o += "\"\"";
            else csv_field(o, s);
            break;
          }
        }
      }
      o.push_back('\n');
      if (o.size() > (1 << 20)) {
        std::fwrite(o.data(), 1, o.size(), stdout);
        o.clear();
      }
    }
  }
  std::fwrite(o.data(), 1, o.size(), stdout);
  return 0;
}

int cmd_verify(int argc, char** argv) {
  if (argc < 2) usage();
  ConvertOptions opt;
  Table t = load_table(argv[1]);
  std::string err = compare_with_input(argv[0], opt, t);
  if (!err.empty()) {
    std::printf("MISMATCH: %s\n", err.c_str());
    return 1;
  }
  std::printf("OK: %zu rows x %zu columns match %s\n", t.rows(), t.schema.size(), argv[0]);
  return 0;
}

int cmd_gen(int argc, char** argv) {
  if (argc < 1) usage();
  uint64_t rows = std::stoull(argv[0]), seed = 42;
  std::string out;
  bool jsonl = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-o" && i + 1 < argc) out = argv[++i];
    else if (a == "--jsonl") jsonl = true;
    else if (a == "--seed" && i + 1 < argc) seed = std::stoull(argv[++i]);
    else usage();
  }
  if (out.empty()) usage();
  const uint64_t bytes = generate_events(out, rows, jsonl, seed);
  std::printf("wrote %llu rows, %.1f MB to %s\n", (unsigned long long)rows, double(bytes) / 1e6, out.c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) usage();
  const std::string cmd = argv[1];
  try {
    if (cmd == "convert") return cmd_convert(argc - 2, argv + 2);
    if (cmd == "info") return cmd_info(argc - 2, argv + 2);
    if (cmd == "cat") return cmd_cat(argc - 2, argv + 2);
    if (cmd == "verify") return cmd_verify(argc - 2, argv + 2);
    if (cmd == "gen") return cmd_gen(argc - 2, argv + 2);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  usage();
}
