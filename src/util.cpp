#include "util.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/syscall.h>

#if defined(__linux__) && defined(SYS_getrandom)
#define MNEMO_HAVE_GETRANDOM_SYSCALL 1
#endif

namespace mnemo {

namespace {

u64 g_hash_seed = 0x9E3779B97F4A7C15ULL;
u64 g_rng[4] = {0x243F6A8885A308D3ULL, 0x13198A2E03707344ULL, 0xA4093822299F31D0ULL,
                0x082EFA98EC4E6C89ULL};
LogLevel g_level = LogLevel::Notice;

inline u64 rotl(u64 x, int k) { return (x << k) | (x >> (64 - k)); }

i64 clock_ns(clockid_t id) {
  timespec ts{};
  clock_gettime(id, &ts);
  return static_cast<i64>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void fill_entropy(void* p, std::size_t n) {
  auto* d = static_cast<unsigned char*>(p);
  std::size_t off = 0;
#ifdef MNEMO_HAVE_GETRANDOM_SYSCALL
  while (off < n) {
    const long r = ::syscall(SYS_getrandom, d + off, n - off, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;
    off += static_cast<std::size_t>(r);
  }
#endif
  if (off < n) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      while (off < n) {
        ssize_t r = read(fd, d + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += static_cast<std::size_t>(r);
      }
      close(fd);
    }
  }
  if (off < n) {  // last resort: weak but non-constant
    u64 t = static_cast<u64>(clock_ns(CLOCK_MONOTONIC)) ^ (static_cast<u64>(getpid()) << 32);
    for (; off < n; ++off) {
      t = t * 6364136223846793005ULL + 1442695040888963407ULL;
      d[off] = static_cast<unsigned char>(t >> 56);
    }
  }
}

inline u64 mix(u64 a, u64 b) {
  __uint128_t r = static_cast<__uint128_t>(a) * b;
  return static_cast<u64>(r) ^ static_cast<u64>(r >> 64);
}

// Returns -1 if `p[pi]` is not a well-formed '[...]' class, else 0/1 = no match/match.
// On success `*next` is the pattern index just past the closing ']'.
int match_class(std::string_view p, std::size_t pi, unsigned char ch, std::size_t* next) {
  std::size_t j = pi + 1;
  bool negate = false;
  if (j < p.size() && p[j] == '^') {
    negate = true;
    ++j;
  }
  bool matched = false;
  while (j < p.size()) {
    unsigned char c = static_cast<unsigned char>(p[j]);
    if (c == ']') {
      *next = j + 1;
      return matched != negate ? 1 : 0;
    }
    if (c == '\\' && j + 1 < p.size()) {
      ++j;
      if (static_cast<unsigned char>(p[j]) == ch) matched = true;
      ++j;
    } else if (j + 2 < p.size() && p[j + 1] == '-' && p[j + 2] != ']') {
      unsigned char lo = c, hi = static_cast<unsigned char>(p[j + 2]);
      if (lo > hi) std::swap(lo, hi);
      if (ch >= lo && ch <= hi) matched = true;
      j += 3;
    } else {
      if (c == ch) matched = true;
      ++j;
    }
  }
  return -1;
}

}  // namespace

// ---- time ---------------------------------------------------------------------

i64 wall_ms() { return clock_ns(CLOCK_REALTIME) / 1000000; }
i64 mono_ms() { return clock_ns(CLOCK_MONOTONIC) / 1000000; }
i64 mono_us() { return clock_ns(CLOCK_MONOTONIC) / 1000; }

// ---- randomness ---------------------------------------------------------------

void rand_init() {
  fill_entropy(g_rng, sizeof g_rng);
  if ((g_rng[0] | g_rng[1] | g_rng[2] | g_rng[3]) == 0) g_rng[0] = 1;
  fill_entropy(&g_hash_seed, sizeof g_hash_seed);
}

u64 rand_u64() {
  const u64 result = rotl(g_rng[1] * 5, 7) * 9;
  const u64 t = g_rng[1] << 17;
  g_rng[2] ^= g_rng[0];
  g_rng[3] ^= g_rng[1];
  g_rng[1] ^= g_rng[2];
  g_rng[0] ^= g_rng[3];
  g_rng[2] ^= t;
  g_rng[3] = rotl(g_rng[3], 45);
  return result;
}

u64 hash_bytes(std::string_view s) {
  const char* p = s.data();
  std::size_t n = s.size();
  u64 h = g_hash_seed ^ (static_cast<u64>(n) * 0x9E3779B97F4A7C15ULL);
  while (n >= 8) {
    u64 w;
    std::memcpy(&w, p, 8);
    h = mix(h ^ w, 0xA0761D6478BD642FULL);
    p += 8;
    n -= 8;
  }
  if (n > 0) {
    u64 w = 0;
    std::memcpy(&w, p, n);
    h = mix(h ^ w, 0xE7037ED1A0B428DBULL ^ static_cast<u64>(n));
  }
  return mix(h, 0x8EBC6AF09C88C6E3ULL ^ g_hash_seed);
}

// ---- numbers ------------------------------------------------------------------

std::optional<i64> parse_i64(std::string_view s) {
  if (s.empty() || s.size() > 20) return std::nullopt;
  std::size_t i = 0;
  if (s[0] == '-') {
    if (s.size() == 1) return std::nullopt;
    i = 1;
  }
  if (s[i] == '0' && (s.size() > i + 1 || i == 1)) return std::nullopt;  // "007", "-0"
  i64 v = 0;
  auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
  return v;
}

std::optional<double> parse_double(std::string_view s) {
  if (s.empty() || s.size() > 64) return std::nullopt;
  if (s[0] == ' ' || s[0] == '\t' || s[0] == '\n' || s[0] == '\r') return std::nullopt;
  char buf[72];
  std::memcpy(buf, s.data(), s.size());
  buf[s.size()] = '\0';
  char* end = nullptr;
  errno = 0;
  double d = std::strtod(buf, &end);
  if (end == buf || static_cast<std::size_t>(end - buf) != s.size()) return std::nullopt;
  if (errno == ERANGE && (std::isinf(d) || d == 0.0)) return std::nullopt;
  if (std::isnan(d)) return std::nullopt;
  return d;
}

std::string format_double(double d) {
  if (std::isinf(d)) return d > 0 ? "inf" : "-inf";
  char buf[40];
  int n = std::snprintf(buf, sizeof buf, "%.17g", d);
  return std::string(buf, static_cast<std::size_t>(n));
}

// ---- strings ------------------------------------------------------------------

bool ieq(std::string_view a, std::string_view upper) {
  if (a.size() != upper.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char c = a[i];
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c != upper[i]) return false;
  }
  return true;
}

bool glob_match(std::string_view p, std::string_view s) {
  constexpr std::size_t npos = static_cast<std::size_t>(-1);
  std::size_t pi = 0, si = 0, star = npos, mark = 0;
  while (si < s.size()) {
    bool advanced = false;
    if (pi < p.size()) {
      char c = p[pi];
      if (c == '*') {
        while (pi < p.size() && p[pi] == '*') ++pi;
        if (pi == p.size()) return true;
        star = pi;
        mark = si;
        continue;
      }
      if (c == '?') {
        ++pi;
        ++si;
        advanced = true;
      } else if (c == '[') {
        std::size_t next = 0;
        int r = match_class(p, pi, static_cast<unsigned char>(s[si]), &next);
        if (r == 1) {
          pi = next;
          ++si;
          advanced = true;
        } else if (r == -1 && s[si] == '[') {  // unterminated class: literal '['
          ++pi;
          ++si;
          advanced = true;
        }
      } else {
        if (c == '\\' && pi + 1 < p.size()) {
          ++pi;
          c = p[pi];
        }
        if (c == s[si]) {
          ++pi;
          ++si;
          advanced = true;
        }
      }
    }
    if (advanced) continue;
    if (star == npos) return false;
    pi = star;
    si = ++mark;
  }
  while (pi < p.size() && p[pi] == '*') ++pi;
  return pi == p.size();
}

// ---- logging ------------------------------------------------------------------

void log_set_level(LogLevel level) { g_level = level; }
LogLevel log_level() { return g_level; }

void log_msg(LogLevel level, const char* fmt, ...) {
  if (static_cast<int>(level) < static_cast<int>(g_level)) return;
  i64 ms = wall_ms();
  time_t secs = static_cast<time_t>(ms / 1000);
  tm tmv{};
  localtime_r(&secs, &tmv);
  char ts[32];
  std::strftime(ts, sizeof ts, "%d %b %H:%M:%S", &tmv);
  char mark = level == LogLevel::Debug ? '.' : (level == LogLevel::Notice ? '*' : '#');
  char line[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  std::fprintf(stderr, "%d:M %s.%03d %c %s\n", static_cast<int>(getpid()), ts,
               static_cast<int>(ms % 1000), mark, line);
}

}  // namespace mnemo
