// Compiled as C++20 (Arrow headers need it); see CMakeLists.txt.
#include "pcc/parquet_io.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>

#include <climits>
#include <cstring>
#include <stdexcept>

namespace pcc {

namespace {

void check(const arrow::Status& s) {
  if (!s.ok()) throw std::runtime_error("arrow: " + s.ToString());
}
template <class T>
T unwrap(arrow::Result<T> r) {
  if (!r.ok()) throw std::runtime_error("arrow: " + r.status().ToString());
  return std::move(r).ValueUnsafe();
}

std::shared_ptr<arrow::DataType> arrow_type(Type t) {
  switch (t) {
    case Type::Int64: return arrow::int64();
    case Type::Float64: return arrow::float64();
    case Type::String: return arrow::utf8();
    case Type::Timestamp: return arrow::timestamp(arrow::TimeUnit::MICRO);
  }
  return nullptr;
}

struct ArrowPrepared : PreparedColumn {
  std::shared_ptr<arrow::Array> array;
};

class ParquetSink : public Sink {
 public:
  ParquetSink(const std::string& compression, size_t threads) : threads_(threads) {
    if (compression == "snappy") codec_ = arrow::Compression::SNAPPY;
    else if (compression == "zstd") codec_ = arrow::Compression::ZSTD;
    else if (compression == "none") codec_ = arrow::Compression::UNCOMPRESSED;
    else throw std::invalid_argument("unknown parquet compression: " + compression);
  }

  void open(const std::string& path, const Schema& schema) override {
    arrow::FieldVector fields;
    for (const Field& f : schema) fields.push_back(arrow::field(f.name, arrow_type(f.type)));
    schema_ = arrow::schema(fields);
    check(arrow::SetCpuThreadPoolCapacity(int(threads_ ? threads_ : 1)));
    out_ = unwrap(arrow::io::FileOutputStream::Open(path));
    auto props = parquet::WriterProperties::Builder()
                     .compression(codec_)
                     ->enable_dictionary()
                     ->max_row_group_length(int64_t(1) << 40)
                     ->build();
    auto aprops = parquet::ArrowWriterProperties::Builder().set_use_threads(threads_ > 1)->build();
    writer_ = unwrap(parquet::arrow::FileWriter::Open(*schema_, arrow::default_memory_pool(), out_, props, aprops));
  }

  std::unique_ptr<PreparedColumn> prepare(size_t, Column&& c) override {
    const int64_t n = int64_t(c.size());
    std::shared_ptr<arrow::Buffer> bitmap;
    if (c.null_count) {
      auto buf = unwrap(arrow::AllocateBuffer((n + 7) / 8));
      uint8_t* b = buf->mutable_data();
      std::memset(b, 0, size_t((n + 7) / 8));
      for (int64_t i = 0; i < n; ++i)
        if (c.valid[size_t(i)]) b[i >> 3] |= uint8_t(1u << (i & 7));
      bitmap = std::shared_ptr<arrow::Buffer>(std::move(buf));
    }
    const int64_t nulls = int64_t(c.null_count);
    auto p = std::make_unique<ArrowPrepared>();
    switch (c.type) {
      case Type::Int64:
        p->array = std::make_shared<arrow::Int64Array>(n, arrow::Buffer::FromVector(std::move(c.i64)), bitmap, nulls);
        break;
      case Type::Timestamp:
        p->array = std::make_shared<arrow::TimestampArray>(arrow_type(Type::Timestamp), n,
                                                           arrow::Buffer::FromVector(std::move(c.i64)), bitmap, nulls);
        break;
      case Type::Float64:
        p->array = std::make_shared<arrow::DoubleArray>(n, arrow::Buffer::FromVector(std::move(c.f64)), bitmap, nulls);
        break;
      case Type::String: {
        if (c.bytes.size() > size_t(INT32_MAX)) throw std::runtime_error("string column chunk exceeds 2 GiB");
        std::vector<int32_t> offs(c.offsets.begin(), c.offsets.end());
        p->array = std::make_shared<arrow::StringArray>(n, arrow::Buffer::FromVector(std::move(offs)),
                                                        arrow::Buffer::FromString(std::move(c.bytes)), bitmap, nulls);
        break;
      }
    }
    return p;
  }

  void write_row_group(uint64_t rows, std::vector<std::unique_ptr<PreparedColumn>>& columns) override {
    arrow::ArrayVector arrays;
    for (auto& c : columns) arrays.push_back(static_cast<ArrowPrepared&>(*c).array);
    auto batch = arrow::RecordBatch::Make(schema_, int64_t(rows), arrays);
    check(writer_->NewBufferedRowGroup());
    check(writer_->WriteRecordBatch(*batch));
  }

  uint64_t close() override {
    check(writer_->Close());
    check(out_->Close());
    // FileOutputStream::Tell is unavailable after close; the size is measured by the caller if needed.
    return bytes_written_;
  }

 private:
  size_t threads_;
  arrow::Compression::type codec_ = arrow::Compression::SNAPPY;
  std::shared_ptr<arrow::Schema> schema_;
  std::shared_ptr<arrow::io::FileOutputStream> out_;
  std::unique_ptr<parquet::arrow::FileWriter> writer_;
  uint64_t bytes_written_ = 0;
};

template <class ArrayT>
void copy_validity(const ArrayT& a, Column& c) {
  if (a.null_count() == 0) return;
  for (int64_t i = 0; i < a.length(); ++i) {
    if (a.IsNull(i)) {
      if (c.valid.empty()) c.valid.assign(c.size(), 1);
      c.valid[size_t(i)] = 0;
      ++c.null_count;
    }
  }
}

}  // namespace

std::unique_ptr<Sink> make_parquet_sink(const std::string& compression, size_t threads) {
  return std::make_unique<ParquetSink>(compression, threads);
}

Table read_parquet(const std::string& path) {
  auto infile = unwrap(arrow::io::ReadableFile::Open(path));
  auto reader = unwrap(parquet::arrow::OpenFile(infile, arrow::default_memory_pool()));
  std::shared_ptr<arrow::Table> table = unwrap(reader->ReadTable());
  Table out;
  for (int i = 0; i < table->num_columns(); ++i) {
    const auto& f = table->schema()->field(i);
    Type t;
    switch (f->type()->id()) {
      case arrow::Type::INT64: t = Type::Int64; break;
      case arrow::Type::DOUBLE: t = Type::Float64; break;
      case arrow::Type::STRING:
      case arrow::Type::LARGE_STRING: t = Type::String; break;
      case arrow::Type::TIMESTAMP: t = Type::Timestamp; break;
      default: throw std::runtime_error("unsupported parquet column type: " + f->type()->ToString());
    }
    out.schema.push_back({f->name(), t});
    Column col(t);
    for (const auto& chunk : table->column(i)->chunks()) {
      Column part(t);
      const int64_t n = chunk->length();
      switch (f->type()->id()) {
        case arrow::Type::INT64: {
          const auto& a = static_cast<const arrow::Int64Array&>(*chunk);
          part.i64.assign(a.raw_values(), a.raw_values() + n);
          copy_validity(a, part);
          break;
        }
        case arrow::Type::TIMESTAMP: {
          const auto& a = static_cast<const arrow::TimestampArray&>(*chunk);
          part.i64.assign(a.raw_values(), a.raw_values() + n);
          copy_validity(a, part);
          break;
        }
        case arrow::Type::DOUBLE: {
          const auto& a = static_cast<const arrow::DoubleArray&>(*chunk);
          part.f64.assign(a.raw_values(), a.raw_values() + n);
          copy_validity(a, part);
          break;
        }
        case arrow::Type::STRING: {
          const auto& a = static_cast<const arrow::StringArray&>(*chunk);
          for (int64_t k = 0; k < n; ++k) part.append_str(a.IsNull(k) ? std::string_view() : a.GetView(k));
          copy_validity(a, part);
          break;
        }
        default: {
          const auto& a = static_cast<const arrow::LargeStringArray&>(*chunk);
          for (int64_t k = 0; k < n; ++k) part.append_str(a.IsNull(k) ? std::string_view() : a.GetView(k));
          copy_validity(a, part);
          break;
        }
      }
      col.append_column(part);
    }
    out.columns.push_back(std::move(col));
  }
  return out;
}

}  // namespace pcc
