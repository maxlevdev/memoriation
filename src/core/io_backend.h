// IoBackend: the seam that lets mnemo run on epoll *or* io_uring.
//
// The interface is completion-based (the io_uring model): the server submits
// "accept / recv / send" operations and later reaps one completion per
// operation. epoll is a readiness API, so the epoll backend emulates the same
// contract: it waits for readiness and performs the syscall itself, then
// reports the result as a completion. The server never sees the difference.
//
// Contract
//   * Every submit_recv / submit_send produces exactly one Completion.
//   * A buffer handed to submit_* must stay valid and unmoved until that
//     completion has been delivered.
//   * Accept completions are "multishot": the listener stays armed, and each
//     accepted connection yields a Completion with res = new fd (or -errno).
//   * To abort an in-flight operation, shutdown(2) the socket; the pending
//     operation then completes with 0 or an error.
#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "../util.h"

namespace mnemo {

enum class OpKind : u8 { Accept = 0, Recv = 1, Send = 2 };

struct Completion {
  void* ctx;     // the pointer given at submit time (listener ctx for Accept)
  OpKind kind;
  int res;       // bytes transferred / accepted fd / -errno
  bool more;     // Accept only: listener is still armed
};

class IoBackend {
 public:
  virtual ~IoBackend() = default;

  virtual const char* name() const = 0;
  // Must accepted/listening sockets be O_NONBLOCK for this backend?
  virtual bool nonblocking_sockets() const = 0;

  // Starts accepting on an already listening socket.
  virtual bool add_listener(int fd, void* ctx) = 0;
  virtual void submit_recv(int fd, void* ctx, char* buf, std::size_t len) = 0;
  virtual void submit_send(int fd, void* ctx, const char* buf, std::size_t len) = 0;
  // Called right before close(fd), when no operation is in flight for it.
  virtual void forget(int fd) = 0;

  // Flushes submissions, waits up to timeout_ms for completions and writes at
  // most `max` of them to `out`. Returns the count, or -1 on a fatal error.
  virtual int wait(Completion* out, int max, int timeout_ms) = 0;
};

std::unique_ptr<IoBackend> make_epoll_backend(std::string* err);
// Returns nullptr and fills `err` when io_uring is unavailable (old kernel,
// seccomp/container policy, or built without <linux/io_uring.h>).
std::unique_ptr<IoBackend> make_uring_backend(std::string* err);

}  // namespace mnemo
