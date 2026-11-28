// Deterministic synthetic "clickstream events" dataset for tests and benchmarks.
#pragma once

#include <cstdint>
#include <string>

namespace pcc {

// Columns: id, ts, user_id, session_id, country, device, event_type, url,
// status_code, price, quantity, latency_ms, is_premium, ingest_batch.
// Returns the number of bytes written.
uint64_t generate_events(const std::string& path, uint64_t rows, bool jsonl, uint64_t seed = 42);

}  // namespace pcc
