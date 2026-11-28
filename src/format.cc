#include "pcc/format.h"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include "pcc/util.h"

namespace pcc {

namespace {
constexpr char kMagic[4] = {'P', 'C', 'C', '1'};
constexpr uint8_t kVersion = 1;
}  // namespace

uint64_t FileMeta::rows() const {
  uint64_t n = 0;
  for (const auto& rg : row_groups) n += rg.rows;
  return n;
}

PccWriter::~PccWriter() {
  if (f_) std::fclose(f_);
}

void PccWriter::write(const void* p, size_t n) {
  if (n && std::fwrite(p, 1, n, f_) != n) throw std::runtime_error("write failed: " + std::string(std::strerror(errno)));
  offset_ += n;
}

void PccWriter::open(const std::string& path, const Schema& schema) {
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));
  std::setvbuf(f_, nullptr, _IOFBF, 1 << 20);
  meta_ = FileMeta{};
  meta_.schema = schema;
  offset_ = 0;
  write(kMagic, 4);
  write(&kVersion, 1);
}

void PccWriter::write_row_group(uint64_t rows, const std::vector<const EncodedColumn*>& columns) {
  if (columns.size() != meta_.schema.size()) throw std::logic_error("column count mismatch");
  RowGroupMeta rg;
  rg.rows = rows;
  for (const EncodedColumn* c : columns) {
    ColumnChunkMeta m;
    m.offset = offset_;
    m.size = c->bytes.size();
    m.plain_bytes = c->plain_bytes;
    m.null_count = c->null_count;
    m.encoding = c->encoding;
    write(c->bytes.data(), c->bytes.size());
    rg.columns.push_back(m);
  }
  meta_.row_groups.push_back(std::move(rg));
}

uint64_t PccWriter::close() {
  std::string f;
  put_varint(f, meta_.schema.size());
  for (const Field& fd : meta_.schema) {
    put_bytes(f, fd.name);
    f.push_back(char(fd.type));
  }
  put_varint(f, meta_.row_groups.size());
  for (const RowGroupMeta& rg : meta_.row_groups) {
    put_varint(f, rg.rows);
    for (const ColumnChunkMeta& m : rg.columns) {
      put_varint(f, m.offset);
      put_varint(f, m.size);
      f.push_back(char(m.encoding));
      put_varint(f, m.plain_bytes);
      put_varint(f, m.null_count);
    }
  }
  write(f.data(), f.size());
  const uint64_t len = f.size();
  write(&len, 8);
  write(kMagic, 4);
  if (std::fclose(f_) != 0) {
    f_ = nullptr;
    throw std::runtime_error("close failed");
  }
  f_ = nullptr;
  return offset_;
}

PccFile::PccFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  in.seekg(0, std::ios::end);
  const auto size = in.tellg();
  in.seekg(0);
  data_.resize(size_t(size));
  if (!in.read(data_.data(), size)) throw std::runtime_error("cannot read " + path);

  const size_t n = data_.size();
  if (n < 17 || std::memcmp(data_.data(), kMagic, 4) != 0 || std::memcmp(data_.data() + n - 4, kMagic, 4) != 0)
    throw std::runtime_error(path + ": not a pcc file");
  if (uint8_t(data_[4]) != kVersion) throw std::runtime_error(path + ": unsupported version");
  uint64_t flen;
  std::memcpy(&flen, data_.data() + n - 12, 8);
  if (flen > n - 17) throw std::runtime_error(path + ": corrupt footer length");
  const size_t fstart = n - 12 - size_t(flen);
  ByteReader r(reinterpret_cast<const uint8_t*>(data_.data()) + fstart, size_t(flen));
  const uint64_t ncols = r.varint();
  if (ncols > flen) ByteReader::fail();
  for (uint64_t i = 0; i < ncols; ++i) {
    Field fd;
    fd.name = std::string(r.str());
    const uint8_t t = r.raw<uint8_t>();
    if (t < 1 || t > 4) ByteReader::fail();
    fd.type = Type(t);
    meta_.schema.push_back(fd);
  }
  const uint64_t nrg = r.varint();
  if (nrg > flen) ByteReader::fail();
  for (uint64_t g = 0; g < nrg; ++g) {
    RowGroupMeta rg;
    rg.rows = r.varint();
    for (uint64_t c = 0; c < ncols; ++c) {
      ColumnChunkMeta m;
      m.offset = r.varint();
      m.size = r.varint();
      const uint8_t e = r.raw<uint8_t>();
      if (e >= kNumEncodings) ByteReader::fail();
      m.encoding = Encoding(e);
      m.plain_bytes = r.varint();
      m.null_count = r.varint();
      if (m.offset < 5 || m.offset > fstart || m.size > fstart - m.offset) ByteReader::fail();
      rg.columns.push_back(m);
    }
    meta_.row_groups.push_back(std::move(rg));
  }
  if (r.remaining() != 0) ByteReader::fail();
}

Column PccFile::read_column(size_t row_group, size_t column) const {
  const RowGroupMeta& rg = meta_.row_groups.at(row_group);
  const ColumnChunkMeta& m = rg.columns.at(column);
  Column c = decode_column(meta_.schema[column].type, reinterpret_cast<const uint8_t*>(data_.data()) + m.offset,
                           size_t(m.size));
  if (c.size() != rg.rows) ByteReader::fail();
  return c;
}

Table PccFile::read_table() const {
  Table t;
  t.schema = meta_.schema;
  for (size_t c = 0; c < meta_.schema.size(); ++c) {
    Column col(meta_.schema[c].type);
    for (size_t g = 0; g < meta_.row_groups.size(); ++g) {
      if (g == 0) col = read_column(g, c);
      else col.append_column(read_column(g, c));
    }
    t.columns.push_back(std::move(col));
  }
  return t;
}

}  // namespace pcc
