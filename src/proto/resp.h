// RESP2 request parsing (zero-copy) and reply encoding.
//
// The parser is a pure function over a byte range: it never allocates for the
// payload, it hands back string_views that point into the caller's buffer, and
// it reports exactly how many bytes the next request needs when input is
// incomplete, so the caller can skip useless re-parses.
#pragma once

#include <cstddef>
#include <charconv>
#include <string>
#include <string_view>
#include <vector>

#include "../util.h"

namespace mnemo {

constexpr i64 kMaxMultibulk = 1024 * 1024;           // max arguments per command
constexpr i64 kMaxBulkLen = 512LL * 1024 * 1024;     // max bytes per argument
constexpr std::size_t kMaxInlineLen = 64 * 1024;     // max bytes of an inline command

enum class ParseStatus { Ok, NeedMore, Error };

struct ParseOut {
  std::size_t consumed = 0;  // bytes used by the request (valid on Ok)
  std::size_t need = 0;      // total bytes required to finish (valid on NeedMore)
  const char* error = nullptr;
};

// Parses one request from [data, data+len). On Ok, `args` holds the arguments
// (empty for a blank line / "*0"); views are valid until the caller consumes
// the bytes.
ParseStatus parse_request(const char* data, std::size_t len, std::vector<std::string_view>& args,
                          ParseOut& out);

// ---- reply encoding (append to a std::string) ----------------------------------

inline void add_ok(std::string& o) { o.append("+OK\r\n", 5); }
inline void add_simple(std::string& o, std::string_view s) {
  o += '+';
  o.append(s);
  o.append("\r\n", 2);
}
inline void add_error(std::string& o, std::string_view s) {
  o += '-';
  o.append(s);
  o.append("\r\n", 2);
}
inline void add_int(std::string& o, i64 n) {
  char buf[24];
  auto r = std::to_chars(buf, buf + sizeof buf, n);
  o += ':';
  o.append(buf, static_cast<std::size_t>(r.ptr - buf));
  o.append("\r\n", 2);
}
inline void add_len(std::string& o, char prefix, std::size_t n) {
  char buf[24];
  auto r = std::to_chars(buf, buf + sizeof buf, n);
  o += prefix;
  o.append(buf, static_cast<std::size_t>(r.ptr - buf));
  o.append("\r\n", 2);
}
inline void add_bulk(std::string& o, std::string_view s) {
  add_len(o, '$', s.size());
  o.append(s);
  o.append("\r\n", 2);
}
inline void add_null(std::string& o) { o.append("$-1\r\n", 5); }
inline void add_array(std::string& o, std::size_t n) { add_len(o, '*', n); }
inline void add_null_array(std::string& o) { o.append("*-1\r\n", 5); }

}  // namespace mnemo
