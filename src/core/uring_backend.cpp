// io_uring backend, written against the raw kernel ABI (no liburing, so the
// whole project stays dependency-free).
//
// Requirements: Linux >= 5.11 (IORING_FEAT_EXT_ARG for timed waits) and
// IORING_FEAT_NODROP. Accept uses multishot (5.19+) and transparently falls
// back to single-shot re-arming on older kernels.
//
// All completions are first copied from the CQ ring into `ready_`, then handed
// out in batches; that keeps CQ-overflow handling and accept re-arming in one
// place. Submissions are queued in the SQ ring and flushed once per wait().
#include "io_backend.h"

#if defined(__linux__) && __has_include(<linux/io_uring.h>) && \
    __has_include(<linux/time_types.h>) && !defined(MNEMO_NO_URING)
#include <linux/io_uring.h>
#include <linux/time_types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter) && defined(IORING_ENTER_EXT_ARG)
#define MNEMO_HAVE_URING 1
#endif
#endif

#ifdef MNEMO_HAVE_URING

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

#ifndef IORING_ACCEPT_MULTISHOT
#define IORING_ACCEPT_MULTISHOT (1U << 0)
#endif

namespace mnemo {

namespace {

constexpr std::size_t kMaxIo = 1u << 30;
constexpr unsigned kSqEntries = 4096;
constexpr unsigned kCqEntries = 32768;

inline u64 tag(void* ctx, OpKind k) { return reinterpret_cast<u64>(ctx) | static_cast<u64>(k); }

int sys_setup(unsigned entries, io_uring_params* p) {
  return static_cast<int>(::syscall(__NR_io_uring_setup, entries, p));
}
int sys_enter(int fd, unsigned to_submit, unsigned min_complete, unsigned flags, const void* arg,
              std::size_t argsz) {
  return static_cast<int>(
      ::syscall(__NR_io_uring_enter, fd, to_submit, min_complete, flags, arg, argsz));
}

class UringBackend final : public IoBackend {
 public:
  ~UringBackend() override {
    if (sqes_) ::munmap(sqes_, sqes_sz_);
    if (cq_ptr_ && cq_ptr_ != sq_ptr_) ::munmap(cq_ptr_, cq_sz_);
    if (sq_ptr_) ::munmap(sq_ptr_, sq_sz_);
    if (ring_fd_ >= 0) ::close(ring_fd_);
  }

  bool init(std::string* err) {
    io_uring_params p;
    std::memset(&p, 0, sizeof p);
    p.flags = IORING_SETUP_CQSIZE;
    p.cq_entries = kCqEntries;
    int fd = sys_setup(kSqEntries, &p);
    if (fd < 0) {
      if (err) *err = std::string("io_uring_setup: ") + std::strerror(errno);
      return false;
    }
    ring_fd_ = fd;
    if (!(p.features & IORING_FEAT_EXT_ARG) || !(p.features & IORING_FEAT_NODROP)) {
      if (err) *err = "kernel too old (needs Linux 5.11+ for io_uring EXT_ARG/NODROP)";
      return false;
    }
    sq_sz_ = p.sq_off.array + p.sq_entries * sizeof(unsigned);
    cq_sz_ = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
    const bool single = (p.features & IORING_FEAT_SINGLE_MMAP) != 0;
    if (single) sq_sz_ = cq_sz_ = std::max(sq_sz_, cq_sz_);

    sq_ptr_ = ::mmap(nullptr, sq_sz_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd_,
                     IORING_OFF_SQ_RING);
    if (sq_ptr_ == MAP_FAILED) {
      sq_ptr_ = nullptr;
      return fail(err, "mmap(SQ ring)");
    }
    if (single) {
      cq_ptr_ = sq_ptr_;
    } else {
      cq_ptr_ = ::mmap(nullptr, cq_sz_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                       ring_fd_, IORING_OFF_CQ_RING);
      if (cq_ptr_ == MAP_FAILED) {
        cq_ptr_ = nullptr;
        return fail(err, "mmap(CQ ring)");
      }
    }
    sqes_sz_ = p.sq_entries * sizeof(io_uring_sqe);
    sqes_ = static_cast<io_uring_sqe*>(::mmap(nullptr, sqes_sz_, PROT_READ | PROT_WRITE,
                                              MAP_SHARED | MAP_POPULATE, ring_fd_,
                                              IORING_OFF_SQES));
    if (sqes_ == MAP_FAILED) {
      sqes_ = nullptr;
      return fail(err, "mmap(SQEs)");
    }

    auto* sq = static_cast<char*>(sq_ptr_);
    sq_head_ = reinterpret_cast<unsigned*>(sq + p.sq_off.head);
    sq_tail_ = reinterpret_cast<unsigned*>(sq + p.sq_off.tail);
    sq_mask_ = *reinterpret_cast<unsigned*>(sq + p.sq_off.ring_mask);
    sq_array_ = reinterpret_cast<unsigned*>(sq + p.sq_off.array);
    sq_entries_ = p.sq_entries;
    auto* cq = static_cast<char*>(cq_ptr_);
    cq_head_ = reinterpret_cast<unsigned*>(cq + p.cq_off.head);
    cq_tail_ = reinterpret_cast<unsigned*>(cq + p.cq_off.tail);
    cq_mask_ = *reinterpret_cast<unsigned*>(cq + p.cq_off.ring_mask);
    cqes_ = reinterpret_cast<io_uring_cqe*>(cq + p.cq_off.cqes);
    sq_local_tail_ = *sq_tail_;
    return true;
  }

  const char* name() const override { return "io_uring"; }
  bool nonblocking_sockets() const override { return false; }

  bool add_listener(int fd, void* ctx) override {
    listen_fd_ = fd;
    listen_ctx_ = ctx;
    return queue_accept();
  }

  void submit_recv(int fd, void* ctx, char* buf, std::size_t len) override {
    io_uring_sqe* sqe = get_sqe();
    if (!sqe) {
      ready_.push_back({ctx, OpKind::Recv, -EBUSY, false});
      return;
    }
    sqe->opcode = IORING_OP_RECV;
    sqe->fd = fd;
    sqe->addr = reinterpret_cast<u64>(buf);
    sqe->len = static_cast<u32>(std::min(len, kMaxIo));
    sqe->user_data = tag(ctx, OpKind::Recv);
  }

  void submit_send(int fd, void* ctx, const char* buf, std::size_t len) override {
    io_uring_sqe* sqe = get_sqe();
    if (!sqe) {
      ready_.push_back({ctx, OpKind::Send, -EBUSY, false});
      return;
    }
    sqe->opcode = IORING_OP_SEND;
    sqe->fd = fd;
    sqe->addr = reinterpret_cast<u64>(buf);
    sqe->len = static_cast<u32>(std::min(len, kMaxIo));
    sqe->msg_flags = MSG_NOSIGNAL;
    sqe->user_data = tag(ctx, OpKind::Send);
  }

  void forget(int) override {}

  int wait(Completion* out, int max, int timeout_ms) override {
    if (accept_rearm_at_ != 0) {
      i64 left = accept_rearm_at_ - mono_ms();
      if (left <= 0) {
        accept_rearm_at_ = 0;
        queue_accept();
      } else if (left < timeout_ms) {
        timeout_ms = static_cast<int>(left);
      }
    }

    reap();
    if (ready_off_ == ready_.size()) {
      // Nothing to hand out: submit what is queued and block for one event.
      publish();
      unsigned pend = sq_local_tail_ - __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE);
      __kernel_timespec ts;
      ts.tv_sec = timeout_ms / 1000;
      ts.tv_nsec = static_cast<long long>(timeout_ms % 1000) * 1000000LL;
      io_uring_getevents_arg arg;
      std::memset(&arg, 0, sizeof arg);
      arg.ts = reinterpret_cast<u64>(&ts);
      int r = sys_enter(ring_fd_, pend, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg,
                        sizeof arg);
      if (r < 0 && errno != EINTR && errno != ETIME && errno != EAGAIN && errno != EBUSY) {
        log_msg(LogLevel::Warning, "io_uring_enter failed: %s", std::strerror(errno));
        return -1;
      }
      reap();
    } else {
      flush();
    }

    int cnt = 0;
    while (cnt < max && ready_off_ < ready_.size()) out[cnt++] = ready_[ready_off_++];
    if (ready_off_ == ready_.size()) {
      ready_.clear();
      ready_off_ = 0;
    }
    return cnt;
  }

 private:
  bool fail(std::string* err, const char* what) {
    if (err) *err = std::string(what) + ": " + std::strerror(errno);
    return false;
  }

  io_uring_sqe* get_sqe() {
    for (int attempt = 0; attempt < 3; ++attempt) {
      unsigned head = __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE);
      if (sq_local_tail_ - head < sq_entries_) {
        unsigned idx = sq_local_tail_ & sq_mask_;
        io_uring_sqe* sqe = &sqes_[idx];
        std::memset(sqe, 0, sizeof *sqe);
        sq_array_[idx] = idx;
        ++sq_local_tail_;
        return sqe;
      }
      flush();  // SQ ring is full: let the kernel consume entries
    }
    return nullptr;
  }

  void publish() { __atomic_store_n(sq_tail_, sq_local_tail_, __ATOMIC_RELEASE); }

  // Non-blocking submit of everything queued so far.
  void flush() {
    publish();
    unsigned pend = sq_local_tail_ - __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE);
    if (pend == 0) return;
    for (;;) {
      int r = sys_enter(ring_fd_, pend, 0, 0, nullptr, 0);
      if (r >= 0) return;  // may have taken fewer; the rest goes out next time
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EBUSY) {  // CQ overflow: drain, retry later
        if (!in_reap_) reap();
        return;
      }
      log_msg(LogLevel::Warning, "io_uring_enter(submit) failed: %s", std::strerror(errno));
      return;
    }
  }

  bool queue_accept() {
    io_uring_sqe* sqe = get_sqe();
    if (!sqe) return false;
    sqe->opcode = IORING_OP_ACCEPT;
    sqe->fd = listen_fd_;
    sqe->accept_flags = SOCK_CLOEXEC;
    if (multishot_) sqe->ioprio = IORING_ACCEPT_MULTISHOT;
    sqe->user_data = tag(listen_ctx_, OpKind::Accept);
    return true;
  }

  // Moves every available CQE into ready_, handling accept re-arming.
  void reap() {
    in_reap_ = true;
    unsigned head = *cq_head_;  // we are the only writer of cq head
    const unsigned tail = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
    while (head != tail) {
      const io_uring_cqe& cqe = cqes_[head & cq_mask_];
      void* ctx = reinterpret_cast<void*>(cqe.user_data & ~u64{3});
      const OpKind kind = static_cast<OpKind>(cqe.user_data & 3);
      const int res = cqe.res;
      const bool more = (cqe.flags & IORING_CQE_F_MORE) != 0;
      ++head;
      if (kind != OpKind::Accept) {
        ready_.push_back({ctx, kind, res, false});
        continue;
      }
      if (res >= 0) {
        ready_.push_back({ctx, kind, res, true});
        if (!more) queue_accept();  // single-shot mode: re-arm immediately
      } else if (res == -EINVAL && multishot_) {
        multishot_ = false;  // kernel without multishot accept
        queue_accept();
      } else if (res == -ECANCELED) {
        // ignored
      } else {
        ready_.push_back({ctx, kind, res, true});
        if (!more) accept_rearm_at_ = mono_ms() + 100;  // throttle error storms (EMFILE...)
      }
    }
    __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
    in_reap_ = false;
  }

  int ring_fd_ = -1;
  void* sq_ptr_ = nullptr;
  void* cq_ptr_ = nullptr;
  io_uring_sqe* sqes_ = nullptr;
  std::size_t sq_sz_ = 0, cq_sz_ = 0, sqes_sz_ = 0;
  unsigned *sq_head_ = nullptr, *sq_tail_ = nullptr, *sq_array_ = nullptr;
  unsigned sq_mask_ = 0, sq_entries_ = 0, sq_local_tail_ = 0;
  unsigned *cq_head_ = nullptr, *cq_tail_ = nullptr;
  unsigned cq_mask_ = 0;
  io_uring_cqe* cqes_ = nullptr;

  int listen_fd_ = -1;
  void* listen_ctx_ = nullptr;
  bool multishot_ = true;
  i64 accept_rearm_at_ = 0;
  bool in_reap_ = false;  // guards against flush() -> reap() re-entrancy

  std::vector<Completion> ready_;
  std::size_t ready_off_ = 0;
};

}  // namespace

std::unique_ptr<IoBackend> make_uring_backend(std::string* err) {
  auto b = std::make_unique<UringBackend>();
  if (!b->init(err)) return nullptr;
  return b;
}

}  // namespace mnemo

#else  // io_uring headers unavailable at build time

namespace mnemo {
std::unique_ptr<IoBackend> make_uring_backend(std::string* err) {
  if (err) *err = "built without io_uring support (<linux/io_uring.h> not found)";
  return nullptr;
}
}  // namespace mnemo

#endif
