// mnemo - small shared helpers: time, randomness, strict number parsing,
// glob matching and logging. Nothing in here allocates on a hot path except
// where a std::string is returned.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mnemo {

using i64 = std::int64_t;
using u64 = std::uint64_t;
using u32 = std::uint32_t;
using u8 = std::uint8_t;

// ---- time -------------------------------------------------------------------
i64 wall_ms();  // CLOCK_REALTIME, milliseconds since the Unix epoch
i64 mono_ms();  // CLOCK_MONOTONIC, milliseconds
i64 mono_us();  // CLOCK_MONOTONIC, microseconds

// ---- randomness -------------------------------------------------------------
// Seeds the PRNG and the dictionary hash seed from OS entropy. Call once at
// startup (calling it again simply reseeds).
void rand_init();
u64 rand_u64();  // xoshiro256**, not cryptographically secure

// Seeded 64-bit hash for dictionary keys. Not cryptographic: the random seed
// makes hash-flooding impractical for casual attackers, nothing more.
u64 hash_bytes(std::string_view s);

inline u64 next_pow2(u64 n) {
  if (n <= 1) return 1;
  return u64{1} << (64 - static_cast<unsigned>(__builtin_clzll(n - 1)));
}

// ---- strict number conversion ------------------------------------------------
// Canonical decimal only: no spaces, no '+', no leading zeros, no "-0".
std::optional<i64> parse_i64(std::string_view s);
// strtod-based; rejects NaN, trailing garbage, leading whitespace and overflow.
std::optional<double> parse_double(std::string_view s);
// "%.17g", with "inf" / "-inf" for infinities (what RESP2 clients expect).
std::string format_double(double d);

// ---- strings ----------------------------------------------------------------
// Case-insensitive compare against an UPPER-CASE ASCII literal.
bool ieq(std::string_view a, std::string_view upper);
// Redis-style glob: * ? [abc] [^abc] [a-z] and backslash escapes.
bool glob_match(std::string_view pattern, std::string_view str);

// ---- logging ----------------------------------------------------------------
enum class LogLevel { Debug = 0, Notice = 1, Warning = 2 };
void log_set_level(LogLevel level);
LogLevel log_level();
void log_msg(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

}  // namespace mnemo
