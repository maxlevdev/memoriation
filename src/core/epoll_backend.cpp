// epoll backend. Level-triggered, with the interest mask recomputed lazily:
// interest changes are batched and applied once per wait(), so the common
// request/response cycle (recv completes -> recv re-armed) costs no epoll_ctl.
// send() is attempted immediately on submit; EPOLLOUT is only registered when
// the socket buffer is actually full.
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

#include "io_backend.h"

namespace mnemo {

namespace {

constexpr std::size_t kMaxIo = 1u << 30;  // keep lengths inside int for Completion::res

struct FdState {
  void* recv_ctx = nullptr;
  char* recv_buf = nullptr;
  std::size_t recv_len = 0;
  bool recv_pending = false;

  void* send_ctx = nullptr;
  const char* send_buf = nullptr;
  std::size_t send_len = 0;
  bool send_pending = false;

  void* listen_ctx = nullptr;
  bool is_listener = false;

  u32 registered = 0;
  bool in_epoll = false;
  bool dirty = false;
};

class EpollBackend final : public IoBackend {
 public:
  ~EpollBackend() override {
    if (epfd_ >= 0) ::close(epfd_);
  }

  bool init(std::string* err) {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
      if (err) *err = std::string("epoll_create1: ") + std::strerror(errno);
      return false;
    }
    return true;
  }

  const char* name() const override { return "epoll"; }
  bool nonblocking_sockets() const override { return true; }

  bool add_listener(int fd, void* ctx) override {
    FdState& s = state(fd);
    s.is_listener = true;
    s.listen_ctx = ctx;
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) < 0) return false;
    s.in_epoll = true;
    s.registered = EPOLLIN;
    listen_fd_ = fd;
    return true;
  }

  void submit_recv(int fd, void* ctx, char* buf, std::size_t len) override {
    FdState& s = state(fd);
    s.recv_ctx = ctx;
    s.recv_buf = buf;
    s.recv_len = std::min(len, kMaxIo);
    s.recv_pending = true;
    mark_dirty(fd);
  }

  void submit_send(int fd, void* ctx, const char* buf, std::size_t len) override {
    len = std::min(len, kMaxIo);
    for (;;) {
      ssize_t n = ::send(fd, buf, len, MSG_NOSIGNAL);
      if (n >= 0) {
        ready_.push_back({ctx, OpKind::Send, static_cast<int>(n), false});
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      ready_.push_back({ctx, OpKind::Send, -errno, false});
      return;
    }
    FdState& s = state(fd);
    s.send_ctx = ctx;
    s.send_buf = buf;
    s.send_len = len;
    s.send_pending = true;
    mark_dirty(fd);
  }

  void forget(int fd) override {
    if (fd < 0 || static_cast<std::size_t>(fd) >= states_.size()) return;
    FdState& s = states_[static_cast<std::size_t>(fd)];
    if (s.in_epoll) ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
    s = FdState{};
  }

  int wait(Completion* out, int max, int timeout_ms) override {
    for (int fd : dirty_list_) apply_interest(fd);
    dirty_list_.clear();

    int to = timeout_ms;
    if (listener_paused_) {
      i64 left = resume_at_ - mono_ms();
      if (left <= 0)
        resume_listener();
      else
        to = static_cast<int>(std::min<i64>(to, left));
    }
    if (ready_off_ < ready_.size()) to = 0;

    epoll_event evs[256];
    int n = ::epoll_wait(epfd_, evs, 256, to);
    if (n < 0) {
      if (errno != EINTR) return -1;
      n = 0;
    }
    for (int i = 0; i < n; ++i) handle(evs[i].data.fd, evs[i].events);

    int cnt = 0;
    while (cnt < max && ready_off_ < ready_.size()) out[cnt++] = ready_[ready_off_++];
    if (ready_off_ == ready_.size()) {
      ready_.clear();
      ready_off_ = 0;
    }
    return cnt;
  }

 private:
  FdState& state(int fd) {
    std::size_t i = static_cast<std::size_t>(fd);
    if (i >= states_.size()) states_.resize(std::max(i + 1, states_.size() * 2 + 64));
    return states_[i];
  }

  void mark_dirty(int fd) {
    FdState& s = state(fd);
    if (!s.dirty) {
      s.dirty = true;
      dirty_list_.push_back(fd);
    }
  }

  void apply_interest(int fd) {
    FdState& s = state(fd);
    s.dirty = false;
    if (s.is_listener) return;
    u32 want = (s.recv_pending ? static_cast<u32>(EPOLLIN) : 0u) |
               (s.send_pending ? static_cast<u32>(EPOLLOUT) : 0u);
    if (want == 0) {
      if (s.in_epoll) {
        ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
        s.in_epoll = false;
        s.registered = 0;
      }
      return;
    }
    epoll_event ev{};
    ev.events = want;
    ev.data.fd = fd;
    if (!s.in_epoll) {
      if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0) {
        s.in_epoll = true;
        s.registered = want;
      }
    } else if (s.registered != want) {
      if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0) s.registered = want;
    }
  }

  void handle(int fd, u32 events) {
    FdState& s = state(fd);
    if (s.is_listener) {
      accept_loop(fd, s);
      return;
    }
    if (s.recv_pending && (events & (EPOLLIN | EPOLLERR | EPOLLHUP))) do_recv(fd, s);
    if (s.send_pending && (events & (EPOLLOUT | EPOLLERR | EPOLLHUP))) do_send(fd, s);
  }

  void do_recv(int fd, FdState& s) {
    for (;;) {
      ssize_t n = ::recv(fd, s.recv_buf, s.recv_len, 0);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // spurious wakeup
        ready_.push_back({s.recv_ctx, OpKind::Recv, -errno, false});
      } else {
        ready_.push_back({s.recv_ctx, OpKind::Recv, static_cast<int>(n), false});
      }
      s.recv_pending = false;
      mark_dirty(fd);
      return;
    }
  }

  void do_send(int fd, FdState& s) {
    for (;;) {
      ssize_t n = ::send(fd, s.send_buf, s.send_len, MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        ready_.push_back({s.send_ctx, OpKind::Send, -errno, false});
      } else {
        ready_.push_back({s.send_ctx, OpKind::Send, static_cast<int>(n), false});
      }
      s.send_pending = false;
      mark_dirty(fd);
      return;
    }
  }

  void accept_loop(int fd, FdState& s) {
    for (int i = 0; i < 128; ++i) {
      int cfd = ::accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (cfd >= 0) {
        ready_.push_back({s.listen_ctx, OpKind::Accept, cfd, true});
        continue;
      }
      if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      ready_.push_back({s.listen_ctx, OpKind::Accept, -errno, true});
      if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM)
        pause_listener(fd, s);
      break;
    }
  }

  // Out of file descriptors: a level-triggered listener would spin, so take it
  // out of the epoll set for a moment instead.
  void pause_listener(int fd, FdState& s) {
    if (!s.in_epoll) return;
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
    s.in_epoll = false;
    listener_paused_ = true;
    resume_at_ = mono_ms() + 100;
  }

  void resume_listener() {
    listener_paused_ = false;
    FdState& s = state(listen_fd_);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &ev) == 0) s.in_epoll = true;
  }

  int epfd_ = -1;
  int listen_fd_ = -1;
  bool listener_paused_ = false;
  i64 resume_at_ = 0;
  std::vector<FdState> states_;
  std::vector<int> dirty_list_;
  std::vector<Completion> ready_;
  std::size_t ready_off_ = 0;
};

}  // namespace

std::unique_ptr<IoBackend> make_epoll_backend(std::string* err) {
  auto b = std::make_unique<EpollBackend>();
  if (!b->init(err)) return nullptr;
  return b;
}

}  // namespace mnemo
