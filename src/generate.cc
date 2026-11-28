#include "pcc/generate.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "pcc/parse.h"

namespace pcc {

namespace {

struct Rng {
  uint64_t s;
  uint64_t next() {
    uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  double uniform() { return double(next() >> 11) * 0x1.0p-53; }
  uint64_t below(uint64_t n) { return next() % n; }
  double normal() {
    const double u1 = uniform() + 1e-12, u2 = uniform();
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
  }
};

uint64_t mix(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

struct Weighted {
  std::vector<const char*> names;
  std::vector<double> cum;
  Weighted(std::initializer_list<std::pair<const char*, double>> items) {
    double t = 0;
    for (auto& [n, w] : items) {
      names.push_back(n);
      t += w;
      cum.push_back(t);
    }
    for (double& c : cum) c /= t;
  }
  size_t pick(Rng& r) const {
    const double u = r.uniform();
    size_t i = 0;
    while (i + 1 < cum.size() && u >= cum[i]) ++i;
    return i;
  }
};

class Out {
 public:
  explicit Out(const std::string& path) : f_(std::fopen(path.c_str(), "wb")) {
    if (!f_) throw std::runtime_error("cannot create " + path);
    buf_.reserve(1 << 20);
  }
  ~Out() {
    if (f_) std::fclose(f_);
  }
  void s(std::string_view v) { buf_.append(v.data(), v.size()); }
  void c(char ch) { buf_.push_back(ch); }
  void i(int64_t v) {
    char b[24];
    auto r = std::to_chars(b, b + sizeof b, v);
    buf_.append(b, size_t(r.ptr - b));
  }
  void f(double v, int prec) {
    char b[48];
    auto r = std::to_chars(b, b + sizeof b, v, std::chars_format::fixed, prec);
    buf_.append(b, size_t(r.ptr - b));
  }
  void maybe_flush() {
    if (buf_.size() > (1 << 20) - 4096) flush();
  }
  uint64_t finish() {
    flush();
    std::fclose(f_);
    f_ = nullptr;
    return written_;
  }

 private:
  void flush() {
    if (std::fwrite(buf_.data(), 1, buf_.size(), f_) != buf_.size()) throw std::runtime_error("write failed");
    written_ += buf_.size();
    buf_.clear();
  }
  std::FILE* f_;
  std::string buf_;
  uint64_t written_ = 0;
};

}  // namespace

uint64_t generate_events(const std::string& path, uint64_t rows, bool jsonl, uint64_t seed) {
  static const Weighted countries{{"US", 28}, {"IN", 10}, {"BR", 7}, {"DE", 6}, {"GB", 6}, {"FR", 5}, {"JP", 5},
                                  {"CA", 4},  {"MX", 4},  {"ID", 3}, {"IT", 3}, {"ES", 3}, {"PL", 2.5}, {"TR", 2},
                                  {"KR", 2},  {"AU", 2},  {"NL", 1.5}, {"SE", 1}, {"AR", 1}, {"NG", 1}, {"EG", 1},
                                  {"ZA", 1},  {"VN", 1},  {"PH", 1}, {"CN", 1}};
  static const Weighted devices{{"mobile", 55}, {"desktop", 35}, {"tablet", 7}, {"tv", 2}, {"console", 1}};
  static const Weighted events{{"page_view", 50}, {"click", 20}, {"search", 10}, {"add_to_cart", 7},
                               {"purchase", 3},   {"login", 5},  {"logout", 3},  {"share", 2}};
  static const Weighted statuses{{"200", 92}, {"304", 4}, {"404", 3}, {"500", 1}};
  static const char* categories[] = {"electronics", "books",  "fashion", "home",   "garden", "toys",  "sports",
                                     "beauty",      "health", "auto",    "grocery", "music", "movies", "games",
                                     "office",      "pets",   "baby",    "tools",  "travel", "jewelry"};

  Rng rng{seed};
  Out o(path);
  const char* names[] = {"id", "ts", "user_id", "session_id", "country", "device", "event_type",
                         "url", "status_code", "price", "quantity", "latency_ms", "is_premium", "ingest_batch"};
  if (!jsonl) {
    for (size_t k = 0; k < 14; ++k) {
      if (k) o.c(',');
      o.s(names[k]);
    }
    o.c('\n');
  }
  int64_t ts_ms = days_from_civil(2026, 1, 1) * 86400000LL;
  char hex[17];
  for (uint64_t i = 0; i < rows; ++i) {
    ts_ms += int64_t(rng.below(21));
    const uint64_t user = rng.below(1000000);
    const uint64_t sess = mix(user * 1315423911ULL ^ uint64_t(ts_ms / 1800000));
    for (int k = 0; k < 16; ++k) hex[k] = "0123456789abcdef"[(sess >> (4 * k)) & 15];
    hex[16] = 0;
    const size_t ev = events.pick(rng);
    const char* ev_name = events.names[ev];
    const bool commerce = ev == 3 || ev == 4;
    std::string url;
    if (ev == 2) url = "/search";
    else if (ev == 5) url = "/login";
    else if (ev == 6) url = "/logout";
    else {
      const double u = rng.uniform();
      const uint64_t item = uint64_t(2000.0 * u * u * u);
      url = std::string("/c/") + categories[rng.below(20)] + "/item/" + std::to_string(item);
    }
    const double price = commerce ? std::round((1.0 + rng.uniform() * 499.0) * 100.0) / 100.0 : 0;
    int64_t qty = 1;
    while (commerce && qty < 10 && rng.uniform() < 0.4) ++qty;
    const double latency = std::exp(4.0 + 0.6 * rng.normal());
    const int premium = (mix(user) % 10) < 2 ? 1 : 0;
    const int64_t batch = int64_t(i / 50000) + 1000;
    const std::string ts = format_timestamp(ts_ms * 1000);
    // a formatted timestamp without millis would have no fraction; keep the width fixed
    std::string ts_fixed = ts.size() == 19 ? ts + ".000" : ts;

    const char* country = countries.names[countries.pick(rng)];
    const char* device = devices.names[devices.pick(rng)];
    const char* status = statuses.names[statuses.pick(rng)];

    if (!jsonl) {
      o.i(int64_t(i + 1)); o.c(',');
      o.s(ts_fixed); o.c(',');
      o.i(int64_t(user)); o.c(',');
      o.s(hex); o.c(',');
      o.s(country); o.c(',');
      o.s(device); o.c(',');
      o.s(ev_name); o.c(',');
      o.s(url); o.c(',');
      o.s(status); o.c(',');
      if (commerce) o.f(price, 2);
      o.c(',');
      if (commerce) o.i(qty);
      o.c(',');
      o.f(latency, 3); o.c(',');
      o.i(premium); o.c(',');
      o.i(batch); o.c('\n');
    } else {
      o.s("{\"id\":"); o.i(int64_t(i + 1));
      o.s(",\"ts\":\""); o.s(ts_fixed);
      o.s("\",\"user_id\":"); o.i(int64_t(user));
      o.s(",\"session_id\":\""); o.s(hex);
      o.s("\",\"country\":\""); o.s(country);
      o.s("\",\"device\":\""); o.s(device);
      o.s("\",\"event_type\":\""); o.s(ev_name);
      o.s("\",\"url\":\""); o.s(url);
      o.s("\",\"status_code\":"); o.s(status);
      o.s(",\"price\":"); if (commerce) o.f(price, 2); else o.s("null");
      o.s(",\"quantity\":"); if (commerce) o.i(qty); else o.s("null");
      o.s(",\"latency_ms\":"); o.f(latency, 3);
      o.s(",\"is_premium\":"); o.i(premium);
      o.s(",\"ingest_batch\":"); o.i(batch);
      o.s("}\n");
    }
    o.maybe_flush();
  }
  return o.finish();
}

}  // namespace pcc
