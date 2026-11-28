#include "pcc/converter.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <future>
#include <stdexcept>
#include <thread>

#include "pcc/format.h"
#include "pcc/thread_pool.h"

namespace pcc {

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

struct PccPrepared : PreparedColumn {
  EncodedColumn enc;
};

class PccSink : public Sink {
 public:
  explicit PccSink(std::optional<Encoding> force) : force_(force) {}

  void open(const std::string& path, const Schema& schema) override {
    writer_.open(path, schema);
    report_.clear();
    for (const Field& f : schema) {
      ColumnReport r;
      r.name = f.name;
      r.type = f.type;
      report_.push_back(r);
    }
  }

  std::unique_ptr<PreparedColumn> prepare(size_t, Column&& data) override {
    auto p = std::make_unique<PccPrepared>();
    std::optional<Encoding> f = force_;
    if (f && !encoding_supported(data.type, *f)) f = Encoding::Plain;
    p->enc = encode_column(data, f);
    return p;
  }

  void write_row_group(uint64_t rows, std::vector<std::unique_ptr<PreparedColumn>>& columns) override {
    std::vector<const EncodedColumn*> encs;
    for (size_t c = 0; c < columns.size(); ++c) {
      const auto& e = static_cast<const PccPrepared&>(*columns[c]).enc;
      encs.push_back(&e);
      ColumnReport& r = report_[c];
      r.plain_bytes += e.plain_bytes;
      r.encoded_bytes += e.bytes.size();
      r.nulls += e.null_count;
      r.chunks_by_encoding[size_t(e.encoding)]++;
    }
    writer_.write_row_group(rows, encs);
  }

  uint64_t close() override { return writer_.close(); }
  std::vector<ColumnReport> report() const override { return report_; }

 private:
  std::optional<Encoding> force_;
  PccWriter writer_;
  std::vector<ColumnReport> report_;
};

void apply_overrides(Schema& schema, const ConvertOptions& opt) {
  for (const auto& [name, type] : opt.type_overrides) {
    bool found = false;
    for (Field& f : schema)
      if (f.name == name) {
        f.type = type;
        found = true;
      }
    if (!found) throw std::invalid_argument("--type: no column named '" + name + "'");
  }
}

}  // namespace

std::unique_ptr<Sink> make_pcc_sink(std::optional<Encoding> force) { return std::make_unique<PccSink>(force); }

MappedFile::MappedFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    throw std::runtime_error("cannot stat " + path);
  }
  size_ = size_t(st.st_size);
  if (size_ > 0) {
    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
      ::close(fd);
      throw std::runtime_error("cannot mmap " + path + ": " + std::strerror(errno));
    }
    ::madvise(p, size_, MADV_WILLNEED);
    data_ = static_cast<const char*>(p);
  }
  ::close(fd);
}

MappedFile::~MappedFile() {
  if (data_) ::munmap(const_cast<char*>(data_), size_);
}

InputFormat detect_format(const std::string& path, const char* data, size_t size) {
  auto ends_with = [&](const char* suf) {
    const size_t n = std::strlen(suf);
    return path.size() >= n && path.compare(path.size() - n, n, suf) == 0;
  };
  if (ends_with(".jsonl") || ends_with(".ndjson") || ends_with(".json")) return InputFormat::JsonLines;
  if (ends_with(".csv") || ends_with(".tsv")) return InputFormat::Csv;
  for (size_t i = 0; i < size; ++i) {
    const char c = data[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    return c == '{' ? InputFormat::JsonLines : InputFormat::Csv;
  }
  return InputFormat::Csv;
}

size_t resolve_threads(size_t requested) {
  if (requested) return requested;
  const unsigned hc = std::thread::hardware_concurrency();
  return hc ? hc : 1;
}

ConvertStats convert_file(const std::string& input, const std::string& output, Sink& sink,
                          const ConvertOptions& opt) {
  const auto t0 = Clock::now();
  ConvertStats st;
  MappedFile mf(input);
  const char* data = mf.data();
  const size_t size = mf.size();

  ParseOptions popt;
  popt.format = opt.input == InputFormat::Auto ? detect_format(input, data, size) : opt.input;
  popt.delimiter = opt.delimiter;
  InferResult inf = infer_schema(data, size, popt, opt.infer_rows);
  apply_overrides(inf.schema, opt);
  popt.row_bytes_hint = size_t(inf.avg_row_bytes > 1 ? inf.avg_row_bytes : 1);
  const Schema schema = inf.schema;
  const size_t ncols = schema.size();

  const size_t chunk_bytes = opt.chunk_bytes ? opt.chunk_bytes : 1;
  const auto chunks = split_chunks(data, size, inf.data_start, chunk_bytes);
  const size_t per_rg = std::max<size_t>(1, opt.row_group_bytes / chunk_bytes);
  const size_t nrg = (chunks.size() + per_rg - 1) / per_rg;
  const size_t threads = resolve_threads(opt.threads);

  st.input_format = popt.format;
  st.schema = schema;
  st.input_bytes = size;
  st.chunks = chunks.size();
  st.threads = threads;

  sink.open(output, schema);

  std::atomic<int64_t> parse_ns{0}, prepare_ns{0};
  using Parsed = std::vector<Column>;
  using Prepared = std::unique_ptr<PreparedColumn>;
  struct PendingRowGroup {
    uint64_t rows;
    std::vector<std::future<Prepared>> columns;
  };

  // Declared after everything the tasks reference, so it is joined first.
  ThreadPool pool(threads);
  std::vector<std::future<Parsed>> parsed(chunks.size());
  std::deque<PendingRowGroup> pending;
  size_t submitted = 0;
  const size_t lookahead = std::max<size_t>(2 * threads, 2 * per_rg);

  auto submit_parse_until = [&](size_t limit) {
    limit = std::min(limit, chunks.size());
    for (; submitted < limit; ++submitted) {
      const size_t b = chunks[submitted].first, e = chunks[submitted].second;
      parsed[submitted] = pool.submit([=, &schema, &popt, &parse_ns] {
        const auto t = Clock::now();
        Parsed cols = parse_chunk(data + b, data + e, b, schema, popt);
        parse_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count();
        return cols;
      });
    }
  };

  auto flush_front = [&] {
    PendingRowGroup& p = pending.front();
    std::vector<Prepared> cols;
    cols.reserve(p.columns.size());
    for (auto& f : p.columns) cols.push_back(f.get());
    const auto t = Clock::now();
    sink.write_row_group(p.rows, cols);
    st.write_seconds += seconds_since(t);
    st.rows += p.rows;
    ++st.row_groups;
    pending.pop_front();
  };

  for (size_t g = 0; g < nrg; ++g) {
    const size_t cb = g * per_rg, ce = std::min(cb + per_rg, chunks.size());
    submit_parse_until(ce + lookahead);
    auto parts = std::make_shared<std::vector<Parsed>>();
    parts->reserve(ce - cb);
    for (size_t k = cb; k < ce; ++k) parts->push_back(parsed[k].get());
    uint64_t rows = 0;
    if (ncols)
      for (const Parsed& p : *parts) rows += p[0].size();
    if (rows == 0) continue;  // e.g. a chunk of blank lines

    PendingRowGroup prg;
    prg.rows = rows;
    for (size_t c = 0; c < ncols; ++c) {
      prg.columns.push_back(pool.submit([parts, c, &sink, &prepare_ns] {
        const auto t = Clock::now();
        auto& v = *parts;
        Column merged = std::move(v[0][c]);
        if (v.size() > 1) {
          size_t n = merged.size(), sb = merged.bytes.size();
          for (size_t k = 1; k < v.size(); ++k) n += v[k][c].size(), sb += v[k][c].bytes.size();
          merged.reserve(n, sb);
          for (size_t k = 1; k < v.size(); ++k) {
            merged.append_column(v[k][c]);
            v[k][c] = Column();
          }
        }
        Prepared out = sink.prepare(c, std::move(merged));
        prepare_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count();
        return out;
      }));
    }
    pending.push_back(std::move(prg));
    while (pending.size() > 2) flush_front();
  }
  while (!pending.empty()) flush_front();

  sink.close();
  struct stat ost;
  st.output_bytes = ::stat(output.c_str(), &ost) == 0 ? uint64_t(ost.st_size) : 0;
  st.parse_cpu = double(parse_ns.load()) * 1e-9;
  st.prepare_cpu = double(prepare_ns.load()) * 1e-9;
  st.seconds = seconds_since(t0);
  return st;
}

std::string compare_with_input(const std::string& input, const ConvertOptions& opt, const Table& decoded) {
  MappedFile mf(input);
  ParseOptions popt;
  popt.format = opt.input == InputFormat::Auto ? detect_format(input, mf.data(), mf.size()) : opt.input;
  popt.delimiter = opt.delimiter;
  InferResult inf = infer_schema(mf.data(), mf.size(), popt, opt.infer_rows);
  if (inf.schema.size() != decoded.schema.size())
    return "column count differs: input " + std::to_string(inf.schema.size()) + ", output " +
           std::to_string(decoded.schema.size());
  for (size_t i = 0; i < inf.schema.size(); ++i)
    if (inf.schema[i].name != decoded.schema[i].name)
      return "column " + std::to_string(i) + " name differs: '" + inf.schema[i].name + "' vs '" +
             decoded.schema[i].name + "'";
  const Schema& schema = decoded.schema;  // parse with the stored types
  std::vector<Column> ref = parse_chunk(mf.data() + inf.data_start, mf.data() + mf.size(), inf.data_start, schema, popt);
  for (size_t i = 0; i < schema.size(); ++i) {
    std::string why;
    if (!columns_equal(ref[i], decoded.columns[i], &why)) return "column '" + schema[i].name + "': " + why;
  }
  return "";
}

}  // namespace pcc
