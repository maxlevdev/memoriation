// ByteBuf: a contiguous read buffer. Bytes are appended at the write cursor
// (by recv) and consumed from the read cursor (by the parser). When everything
// has been consumed the cursors snap back to zero, and an oversized allocation
// is released so an idle connection stays cheap.
#pragma once

#include <cstdlib>
#include <cstring>
#include <new>

namespace mnemo {

class ByteBuf {
 public:
  ByteBuf() = default;
  ByteBuf(const ByteBuf&) = delete;
  ByteBuf& operator=(const ByteBuf&) = delete;
  ~ByteBuf() { std::free(d_); }

  std::size_t readable() const { return w_ - r_; }
  const char* rdata() const { return d_ + r_; }
  std::size_t capacity() const { return cap_; }

  void consume(std::size_t n) {
    r_ += n;
    if (r_ == w_) {
      r_ = w_ = 0;
      if (cap_ > kReleaseAbove) release();
    }
  }

  // Guarantees at least `n` contiguous writable bytes and returns the write
  // pointer. May move or reallocate existing data, so never call it while a
  // pending recv still points into the buffer.
  char* prepare(std::size_t n) {
    if (cap_ - w_ >= n) return d_ + w_;
    const std::size_t live = w_ - r_;
    if (r_ > 0) {
      std::memmove(d_, d_ + r_, live);
      r_ = 0;
      w_ = live;
      if (cap_ - w_ >= n) return d_ + w_;
    }
    std::size_t ncap = cap_ ? cap_ : kInitial;
    while (ncap - w_ < n) {
      if (ncap > static_cast<std::size_t>(-1) / 2) throw std::bad_alloc();
      ncap *= 2;
    }
    void* nd = std::realloc(d_, ncap);
    if (!nd) throw std::bad_alloc();
    d_ = static_cast<char*>(nd);
    cap_ = ncap;
    return d_ + w_;
  }

  std::size_t writable() const { return cap_ - w_; }
  void commit(std::size_t n) { w_ += n; }

 private:
  static constexpr std::size_t kInitial = 16 * 1024;
  static constexpr std::size_t kReleaseAbove = 64 * 1024;

  void release() {
    std::free(d_);
    d_ = nullptr;
    cap_ = 0;
  }

  char* d_ = nullptr;
  std::size_t cap_ = 0;
  std::size_t r_ = 0;
  std::size_t w_ = 0;
};

}  // namespace mnemo
