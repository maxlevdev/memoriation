#include "resp.h"

#include <algorithm>
#include <cstring>

namespace mnemo {

namespace {

constexpr std::size_t npos = static_cast<std::size_t>(-1);
constexpr std::size_t kHeaderWindow = 32;  // "$<20 digits>\r\n" always fits

// Index of the '\r' of the first "\r\n" in [p, p+n), or npos.
std::size_t find_crlf(const char* p, std::size_t n) {
  std::size_t from = 0;
  while (from < n) {
    const void* r = std::memchr(p + from, '\r', n - from);
    if (!r) return npos;
    std::size_t i = static_cast<std::size_t>(static_cast<const char*>(r) - p);
    if (i + 1 >= n) return npos;  // '\r' is the last byte we have
    if (p[i + 1] == '\n') return i;
    from = i + 1;
  }
  return npos;
}

bool parse_len(const char* p, std::size_t n, i64* out) {
  if (n == 0) return false;
  i64 v = 0;
  auto r = std::from_chars(p, p + n, v);
  if (r.ec != std::errc() || r.ptr != p + n) return false;
  *out = v;
  return true;
}

}  // namespace

ParseStatus parse_request(const char* data, std::size_t len, std::vector<std::string_view>& args,
                          ParseOut& out) {
  args.clear();
  out = ParseOut{};
  if (len == 0) {
    out.need = 1;
    return ParseStatus::NeedMore;
  }

  if (data[0] == '*') {
    std::size_t cr = find_crlf(data, std::min(len, kHeaderWindow));
    if (cr == npos) {
      if (len >= kHeaderWindow) {
        out.error = "invalid multibulk length";
        return ParseStatus::Error;
      }
      out.need = len + 1;
      return ParseStatus::NeedMore;
    }
    i64 count = 0;
    if (!parse_len(data + 1, cr - 1, &count)) {
      out.error = "invalid multibulk length";
      return ParseStatus::Error;
    }
    std::size_t pos = cr + 2;
    if (count <= 0) {  // "*0" and "*-1" are empty commands: skip them
      out.consumed = pos;
      return ParseStatus::Ok;
    }
    if (count > kMaxMultibulk) {
      out.error = "invalid multibulk length";
      return ParseStatus::Error;
    }
    args.reserve(static_cast<std::size_t>(std::min<i64>(count, 1024)));
    for (i64 i = 0; i < count; ++i) {
      if (pos >= len) {
        out.need = pos + 1;
        return ParseStatus::NeedMore;
      }
      if (data[pos] != '$') {
        out.error = "expected '$' as bulk length prefix";
        return ParseStatus::Error;
      }
      const std::size_t avail = len - pos;
      std::size_t c2 = find_crlf(data + pos, std::min(avail, kHeaderWindow));
      if (c2 == npos) {
        if (avail >= kHeaderWindow) {
          out.error = "invalid bulk length";
          return ParseStatus::Error;
        }
        out.need = len + 1;
        return ParseStatus::NeedMore;
      }
      i64 blen = 0;
      if (!parse_len(data + pos + 1, c2 - 1, &blen) || blen < 0 || blen > kMaxBulkLen) {
        out.error = "invalid bulk length";
        return ParseStatus::Error;
      }
      const std::size_t start = pos + c2 + 2;
      const std::size_t total = start + static_cast<std::size_t>(blen) + 2;
      if (total > len) {
        out.need = total;
        return ParseStatus::NeedMore;
      }
      if (data[total - 2] != '\r' || data[total - 1] != '\n') {
        out.error = "bulk string not terminated by CRLF";
        return ParseStatus::Error;
      }
      args.emplace_back(data + start, static_cast<std::size_t>(blen));
      pos = total;
    }
    out.consumed = pos;
    return ParseStatus::Ok;
  }

  // Inline command (telnet / netcat): whitespace-separated words on one line.
  const std::size_t window = std::min(len, kMaxInlineLen + 1);
  const void* nl = std::memchr(data, '\n', window);
  if (!nl) {
    if (len > kMaxInlineLen) {
      out.error = "too big inline request";
      return ParseStatus::Error;
    }
    out.need = len + 1;
    return ParseStatus::NeedMore;
  }
  std::size_t end = static_cast<std::size_t>(static_cast<const char*>(nl) - data);
  out.consumed = end + 1;
  if (end > 0 && data[end - 1] == '\r') --end;
  std::size_t i = 0;
  while (i < end) {
    while (i < end && (data[i] == ' ' || data[i] == '\t')) ++i;
    std::size_t j = i;
    while (j < end && data[j] != ' ' && data[j] != '\t') ++j;
    if (j > i) args.emplace_back(data + i, j - i);
    i = j;
  }
  return ParseStatus::Ok;
}

}  // namespace mnemo
