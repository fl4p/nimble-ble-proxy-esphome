#pragma once
// Runtime slot limits (API clients, BLE links) below a compiled maximum.

#include <cstdint>

namespace proxy::slot_limit {

// Stored or requested value -> 1..max.
constexpr uint8_t clamp(long v, uint8_t max) {
  return v < 1 ? 1 : v > max ? max : static_cast<uint8_t>(v);
}

// Slots still offered. Lowering the limit below current use keeps every
// existing holder and offers none until use drops under it.
constexpr uint8_t free_count(uint8_t used, uint8_t limit) {
  return used >= limit ? 0 : static_cast<uint8_t>(limit - used);
}

// A new holder is admitted only while use is under the limit.
constexpr bool admits(uint8_t used, uint8_t limit) { return used < limit; }

// Query value "1".."max" (decimal digits only). nullptr on success.
inline const char *parse(const char *s, uint8_t max, uint8_t *out) {
  if (s == nullptr || *s == '\0') return "empty";
  long v = 0;
  for (const char *p = s; *p; ++p) {
    if (*p < '0' || *p > '9') return "not a number";
    v = v * 10 + (*p - '0');
    if (v > 255) return "out of range";
  }
  if (v < 1 || v > max) return "out of range";
  *out = static_cast<uint8_t>(v);
  return nullptr;
}

}  // namespace proxy::slot_limit
