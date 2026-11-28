#include "pcc/encoding.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <vector>

#include "pcc/util.h"

namespace pcc {

const char* encoding_name(Encoding e) {
  switch (e) {
    case Encoding::Plain: return "plain";
    case Encoding::Rle: return "rle";
    case Encoding::Dict: return "dict";
    case Encoding::Delta: return "delta";
  }
  return "?";
}

bool parse_encoding_name(std::string_view s, Encoding& out) {
  for (int i = 0; i < kNumEncodings; ++i) {
    if (s == encoding_name(Encoding(i))) {
      out = Encoding(i);
      return true;
    }
  }
  return false;
}

bool encoding_supported(Type t, Encoding e) {
  return e != Encoding::Delta || t == Type::Int64 || t == Type::Timestamp;
}

namespace {

inline uint64_t mix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

// Physical value kinds. Each provides get/size/put/read/append/hash.
struct IntK {
  using V = int64_t;
  static V get(const Column& c, size_t i) { return c.i64[i]; }
  static size_t size(V v) { return varint_size(zigzag(v)); }
  static void put(std::string& o, V v) { put_varint(o, zigzag(v)); }
  static V read(ByteReader& r) { return unzigzag(r.varint()); }
  static void append(Column& c, V v) { c.i64.push_back(v); }
  static uint64_t hash(V v) { return mix64(uint64_t(v)); }
};

struct FloatK {
  using V = uint64_t;  // bit pattern: dictionary/RLE equality is bitwise
  static V get(const Column& c, size_t i) {
    V v;
    std::memcpy(&v, &c.f64[i], 8);
    return v;
  }
  static size_t size(V) { return 8; }
  static void put(std::string& o, V v) { put_raw(o, v); }
  static V read(ByteReader& r) { return r.raw<uint64_t>(); }
  static void append(Column& c, V v) {
    double d;
    std::memcpy(&d, &v, 8);
    c.f64.push_back(d);
  }
  static uint64_t hash(V v) { return mix64(v); }
};

struct StrK {
  using V = std::string_view;
  static V get(const Column& c, size_t i) { return c.str(i); }
  static size_t size(V v) { return varint_size(v.size()) + v.size(); }
  static void put(std::string& o, V v) { put_bytes(o, v); }
  static V read(ByteReader& r) { return r.str(); }
  static void append(Column& c, V v) {
    c.bytes.append(v.data(), v.size());
    c.offsets.push_back(c.bytes.size());
  }
  static uint64_t hash(V v) { return std::hash<std::string_view>{}(v); }
};

// ---- PLAIN ------------------------------------------------------------------

size_t plain_size(const Column& c) {
  const size_t n = c.size();
  if (c.type != Type::String) return n * 8;
  size_t s = 0;
  for (size_t i = 0; i < n; ++i) s += StrK::size(c.str(i));
  return s;
}

void plain_encode(const Column& c, std::string& o) {
  const size_t n = c.size();
  switch (c.type) {
    case Type::Int64:
    case Type::Timestamp: o.append(reinterpret_cast<const char*>(c.i64.data()), n * 8); break;
    case Type::Float64: o.append(reinterpret_cast<const char*>(c.f64.data()), n * 8); break;
    case Type::String:
      for (size_t i = 0; i < n; ++i) put_bytes(o, c.str(i));
      break;
  }
}

void plain_decode(ByteReader& r, size_t n, Column& c) {
  switch (c.type) {
    case Type::Int64:
    case Type::Timestamp: {
      r.need(n * 8);
      c.i64.resize(n);
      std::memcpy(c.i64.data(), r.ptr(), n * 8);
      r.skip(n * 8);
      break;
    }
    case Type::Float64: {
      r.need(n * 8);
      c.f64.resize(n);
      std::memcpy(c.f64.data(), r.ptr(), n * 8);
      r.skip(n * 8);
      break;
    }
    case Type::String:
      c.offsets.reserve(n + 1);
      for (size_t i = 0; i < n; ++i) StrK::append(c, r.str());
      break;
  }
}

// ---- RLE --------------------------------------------------------------------

template <class K>
size_t rle_size(const Column& c, size_t n, size_t& runs) {
  runs = 0;
  size_t s = 0, i = 0;
  while (i < n) {
    const auto v = K::get(c, i);
    size_t j = i + 1;
    while (j < n && K::get(c, j) == v) ++j;
    s += varint_size(j - i) + K::size(v);
    ++runs;
    i = j;
  }
  return s + varint_size(runs);
}

template <class K>
void rle_encode(const Column& c, size_t n, size_t runs, std::string& o) {
  put_varint(o, runs);
  size_t i = 0;
  while (i < n) {
    const auto v = K::get(c, i);
    size_t j = i + 1;
    while (j < n && K::get(c, j) == v) ++j;
    put_varint(o, j - i);
    K::put(o, v);
    i = j;
  }
}

template <class K>
void rle_decode(ByteReader& r, size_t n, Column& c) {
  const uint64_t runs = r.varint();
  size_t total = 0;
  for (uint64_t k = 0; k < runs; ++k) {
    const uint64_t len = r.varint();
    const auto v = K::read(r);
    if (len == 0 || len > n - total) ByteReader::fail();
    for (uint64_t x = 0; x < len; ++x) K::append(c, v);
    total += size_t(len);
  }
  if (total != n) ByteReader::fail();
}

// ---- DICT -------------------------------------------------------------------

template <class K>
struct DictBuilder {
  std::vector<typename K::V> values;
  std::vector<uint32_t> slots;  // index + 1, 0 = empty
  size_t mask;

  DictBuilder() : slots(1024, 0), mask(1023) {}

  uint32_t insert(typename K::V v) {
    size_t h = size_t(K::hash(v)) & mask;
    while (true) {
      const uint32_t s = slots[h];
      if (!s) {
        values.push_back(v);
        slots[h] = uint32_t(values.size());
        if (values.size() * 2 > slots.size()) grow();
        return uint32_t(values.size() - 1);
      }
      if (values[s - 1] == v) return s - 1;
      h = (h + 1) & mask;
    }
  }

  void grow() {
    std::vector<uint32_t> ns(slots.size() * 2, 0);
    const size_t m = ns.size() - 1;
    for (size_t i = 0; i < values.size(); ++i) {
      size_t h = size_t(K::hash(values[i])) & m;
      while (ns[h]) h = (h + 1) & m;
      ns[h] = uint32_t(i + 1);
    }
    slots.swap(ns);
    mask = m;
  }
};

// Cheap pre-check so that (nearly) unique columns don't pay for a full build:
// skip the dictionary if >85% of the first 4096 values are distinct.
template <class K>
bool dict_worth_trying(const Column& c, size_t n) {
  if (n <= 8192) return true;
  DictBuilder<K> b;
  for (size_t i = 0; i < 4096; ++i) {
    b.insert(K::get(c, i));
    if (b.values.size() > 3500) return false;
  }
  return true;
}

template <class K>
bool dict_build(const Column& c, size_t n, size_t limit, std::vector<typename K::V>& dict,
                std::vector<uint32_t>& codes) {
  DictBuilder<K> b;
  codes.resize(n);
  for (size_t i = 0; i < n; ++i) {
    codes[i] = b.insert(K::get(c, i));
    if (b.values.size() > limit) return false;
  }
  dict = std::move(b.values);
  return true;
}

unsigned bit_width_for(size_t dict_size) {
  unsigned w = 0;
  while ((uint64_t(1) << w) < dict_size) ++w;
  return w;
}

size_t code_rle_size(const std::vector<uint32_t>& codes) {
  size_t s = 0, runs = 0, i = 0;
  const size_t n = codes.size();
  while (i < n) {
    size_t j = i + 1;
    while (j < n && codes[j] == codes[i]) ++j;
    s += varint_size(j - i) + varint_size(codes[i]);
    ++runs;
    i = j;
  }
  return s + varint_size(runs);
}

void bitpack(const std::vector<uint32_t>& codes, unsigned w, std::string& o) {
  const size_t nbytes = (codes.size() * w + 7) / 8;
  const size_t start = o.size();
  o.resize(start + nbytes, '\0');
  if (w == 0) return;
  auto* p = reinterpret_cast<uint8_t*>(&o[start]);
  uint64_t acc = 0;
  unsigned bits = 0;
  size_t k = 0;
  for (uint32_t code : codes) {
    acc |= uint64_t(code) << bits;
    bits += w;
    while (bits >= 8) {
      p[k++] = uint8_t(acc);
      acc >>= 8;
      bits -= 8;
    }
  }
  if (bits) p[k++] = uint8_t(acc);
}

struct DictPlan {
  size_t total_size = std::numeric_limits<size_t>::max();
  bool codes_rle = false;
  unsigned width = 0;
};

template <class K>
DictPlan dict_plan(const std::vector<typename K::V>& dict, const std::vector<uint32_t>& codes) {
  DictPlan p;
  size_t s = varint_size(dict.size());
  for (const auto& v : dict) s += K::size(v);
  p.width = bit_width_for(dict.size());
  const size_t packed = 1 + (codes.size() * p.width + 7) / 8;
  const size_t rle = code_rle_size(codes);
  p.codes_rle = rle < packed;
  p.total_size = s + 1 + std::min(packed, rle);
  return p;
}

template <class K>
void dict_encode(const std::vector<typename K::V>& dict, const std::vector<uint32_t>& codes, const DictPlan& plan,
                 std::string& o) {
  put_varint(o, dict.size());
  for (const auto& v : dict) K::put(o, v);
  if (plan.codes_rle) {
    o.push_back(char(1));
    size_t runs = 0;
    for (size_t i = 0; i < codes.size(); ++i)
      if (i == 0 || codes[i] != codes[i - 1]) ++runs;
    put_varint(o, runs);
    size_t i = 0;
    while (i < codes.size()) {
      size_t j = i + 1;
      while (j < codes.size() && codes[j] == codes[i]) ++j;
      put_varint(o, j - i);
      put_varint(o, codes[i]);
      i = j;
    }
  } else {
    o.push_back(char(0));
    o.push_back(char(plan.width));
    bitpack(codes, plan.width, o);
  }
}

template <class K>
void dict_decode(ByteReader& r, size_t n, Column& c) {
  const uint64_t ds = r.varint();
  if (ds > r.remaining()) ByteReader::fail();  // every entry takes >= 1 byte
  std::vector<typename K::V> dict;
  dict.reserve(size_t(ds));
  for (uint64_t i = 0; i < ds; ++i) dict.push_back(K::read(r));
  const uint8_t mode = r.raw<uint8_t>();
  if (mode == 0) {
    const unsigned w = r.raw<uint8_t>();
    if (w > 32) ByteReader::fail();
    const size_t nbytes = (n * w + 7) / 8;
    r.need(nbytes);
    const uint8_t* p = r.ptr();
    const uint64_t mask = w == 0 ? 0 : ((uint64_t(1) << w) - 1);
    uint64_t acc = 0;
    unsigned bits = 0;
    size_t k = 0;
    for (size_t i = 0; i < n; ++i) {
      while (bits < w) {
        acc |= uint64_t(p[k++]) << bits;
        bits += 8;
      }
      const uint64_t code = acc & mask;
      acc >>= w;
      bits -= w;
      if (code >= ds) ByteReader::fail();
      K::append(c, dict[size_t(code)]);
    }
    r.skip(nbytes);
  } else if (mode == 1) {
    const uint64_t runs = r.varint();
    size_t total = 0;
    for (uint64_t k = 0; k < runs; ++k) {
      const uint64_t len = r.varint();
      const uint64_t code = r.varint();
      if (len == 0 || len > n - total || code >= ds) ByteReader::fail();
      for (uint64_t x = 0; x < len; ++x) K::append(c, dict[size_t(code)]);
      total += size_t(len);
    }
    if (total != n) ByteReader::fail();
  } else {
    ByteReader::fail();
  }
}

// ---- DELTA (int64 / timestamp) ---------------------------------------------------

inline int64_t wrap_sub(int64_t a, int64_t b) { return int64_t(uint64_t(a) - uint64_t(b)); }
inline int64_t wrap_add(int64_t a, int64_t b) { return int64_t(uint64_t(a) + uint64_t(b)); }

size_t delta_size(const Column& c) {
  const size_t n = c.i64.size();
  if (n == 0) return 0;
  size_t s = varint_size(zigzag(c.i64[0]));
  for (size_t i = 1; i < n; ++i) s += varint_size(zigzag(wrap_sub(c.i64[i], c.i64[i - 1])));
  return s;
}

void delta_encode(const Column& c, std::string& o) {
  const size_t n = c.i64.size();
  if (n == 0) return;
  put_varint(o, zigzag(c.i64[0]));
  for (size_t i = 1; i < n; ++i) put_varint(o, zigzag(wrap_sub(c.i64[i], c.i64[i - 1])));
}

void delta_decode(ByteReader& r, size_t n, Column& c) {
  if (n == 0) return;
  if (n > r.remaining()) ByteReader::fail();  // >= 1 byte per value
  c.i64.reserve(n);
  int64_t prev = unzigzag(r.varint());
  c.i64.push_back(prev);
  for (size_t i = 1; i < n; ++i) {
    prev = wrap_add(prev, unzigzag(r.varint()));
    c.i64.push_back(prev);
  }
}

// ---- selection -----------------------------------------------------------------

template <class K>
void encode_typed(const Column& c, std::optional<Encoding> force, size_t plain, EncodedColumn& out,
                  std::string& payload) {
  const size_t n = c.size();
  const bool allow_delta = c.type == Type::Int64 || c.type == Type::Timestamp;
  Encoding best = Encoding::Plain;
  size_t best_size = plain;

  size_t runs = 0;
  if (!force || *force == Encoding::Rle) {
    const size_t s = rle_size<K>(c, n, runs);
    if (s < best_size) best = Encoding::Rle, best_size = s;
  }

  std::vector<typename K::V> dict;
  std::vector<uint32_t> codes;
  DictPlan plan;
  if (force ? *force == Encoding::Dict : dict_worth_trying<K>(c, n)) {
    const size_t limit = force ? size_t(std::numeric_limits<uint32_t>::max() - 1)
                               : std::min<size_t>(size_t(1) << 20, n / 2 + 1);
    if (dict_build<K>(c, n, limit, dict, codes)) {
      plan = dict_plan<K>(dict, codes);
      if (plan.total_size < best_size) best = Encoding::Dict, best_size = plan.total_size;
    }
  }

  if (allow_delta && (!force || *force == Encoding::Delta)) {
    const size_t s = delta_size(c);
    if (s < best_size) best = Encoding::Delta, best_size = s;
  }

  if (force) best = *force;
  out.encoding = best;
  switch (best) {
    case Encoding::Plain: plain_encode(c, payload); break;
    case Encoding::Rle: rle_encode<K>(c, n, runs, payload); break;
    case Encoding::Dict: dict_encode<K>(dict, codes, plan, payload); break;
    case Encoding::Delta: delta_encode(c, payload); break;
  }
}

template <class K>
void decode_typed(Encoding e, ByteReader& r, size_t n, Column& c) {
  switch (e) {
    case Encoding::Plain: plain_decode(r, n, c); break;
    case Encoding::Rle: rle_decode<K>(r, n, c); break;
    case Encoding::Dict: dict_decode<K>(r, n, c); break;
    case Encoding::Delta:
      if (!encoding_supported(c.type, e)) ByteReader::fail();
      delta_decode(r, n, c);
      break;
  }
}

}  // namespace

EncodedColumn encode_column(const Column& c, std::optional<Encoding> force) {
  if (force && !encoding_supported(c.type, *force))
    throw std::invalid_argument(std::string("encoding ") + encoding_name(*force) + " is not supported for " +
                                type_name(c.type));
  EncodedColumn out;
  const size_t n = c.size();
  out.plain_bytes = plain_size(c);
  out.null_count = c.null_count;

  std::string payload;
  switch (c.type) {
    case Type::Int64:
    case Type::Timestamp: encode_typed<IntK>(c, force, out.plain_bytes, out, payload); break;
    case Type::Float64: encode_typed<FloatK>(c, force, out.plain_bytes, out, payload); break;
    case Type::String: encode_typed<StrK>(c, force, out.plain_bytes, out, payload); break;
  }

  std::string& o = out.bytes;
  const size_t nb = c.null_count ? (n + 7) / 8 : 0;
  o.reserve(2 + 10 + nb + payload.size());
  o.push_back(char(out.encoding));
  o.push_back(char(c.null_count ? 1 : 0));
  put_varint(o, n);
  if (nb) {
    const size_t s = o.size();
    o.resize(s + nb, '\0');
    auto* bm = reinterpret_cast<uint8_t*>(&o[s]);
    for (size_t i = 0; i < n; ++i)
      if (c.valid[i]) bm[i >> 3] |= uint8_t(1u << (i & 7));
  }
  o.append(payload);
  return out;
}

Column decode_column(Type type, const uint8_t* data, size_t size, Encoding* encoding_out) {
  ByteReader r(data, size);
  const uint8_t e = r.raw<uint8_t>();
  const uint8_t flags = r.raw<uint8_t>();
  const uint64_t n64 = r.varint();
  if (e >= kNumEncodings || (flags & ~1u) || n64 > (uint64_t(1) << 40)) ByteReader::fail();
  const size_t n = size_t(n64);
  const Encoding enc = Encoding(e);
  const uint8_t* bm = nullptr;
  if (flags & 1) {
    bm = r.ptr();
    r.skip((n + 7) / 8);
  }
  Column c(type);
  switch (type) {
    case Type::Int64:
    case Type::Timestamp: decode_typed<IntK>(enc, r, n, c); break;
    case Type::Float64: decode_typed<FloatK>(enc, r, n, c); break;
    case Type::String: decode_typed<StrK>(enc, r, n, c); break;
  }
  if (c.size() != n || r.remaining() != 0) ByteReader::fail();
  if (bm) {
    c.valid.resize(n);
    for (size_t i = 0; i < n; ++i) {
      c.valid[i] = uint8_t((bm[i >> 3] >> (i & 7)) & 1);
      if (!c.valid[i]) ++c.null_count;
    }
  }
  if (encoding_out) *encoding_out = enc;
  return c;
}

}  // namespace pcc
