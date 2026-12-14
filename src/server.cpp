#include "server.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "cmd/command.h"
#include "persist/snapshot.h"

namespace mnemo {

namespace {

constexpr i64 kCronMs = 100;                         // 10 Hz housekeeping
constexpr std::size_t kMaxDeferredClientsPerLoop = 64;  // bound continuation work per turn
constexpr std::size_t kReadChunk = 16 * 1024;
constexpr std::size_t kMaxReadStep = 1024 * 1024;
constexpr std::size_t kMaxQueryBuf = 1024ull * 1024 * 1024;   // per-client input cap
constexpr std::size_t kOutPauseBytes = 64ull * 1024 * 1024;   // stop reading above this
constexpr std::size_t kOutResumeBytes = 16ull * 1024 * 1024;  // resume below this
constexpr std::size_t kOutHardBytes = 1024ull * 1024 * 1024;  // disconnect above this

// `auto` backend choice. Flipped after measuring: see docs/BENCHMARKS.md.
constexpr bool kAutoPrefersUring = false;

volatile sig_atomic_t g_stop_signal = 0;
void on_signal(int) { g_stop_signal = 1; }

void appendf(std::string& s, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendf(std::string& s, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n > 0) s.append(buf, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof buf - 1));
}

long rss_kb() {
  FILE* f = std::fopen("/proc/self/statm", "r");
  if (!f) return -1;
  long pages = 0, rss = 0;
  int got = std::fscanf(f, "%ld %ld", &pages, &rss);
  std::fclose(f);
  if (got != 2) return -1;
  return rss * (sysconf(_SC_PAGESIZE) / 1024);
}

}  // namespace

// ---- process-level ---------------------------------------------------------------

void Server::install_signal_handlers() {
  struct sigaction sa;
  std::memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;  // no SA_RESTART: a signal must interrupt the blocking wait
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  std::signal(SIGPIPE, SIG_IGN);
}

Server::Server(Config cfg) : cfg_(std::move(cfg)) {}

Server::~Server() {
  if (listen_fd_ >= 0) ::close(listen_fd_);
  for (Client* c : clients_) {
    if (c->fd >= 0) ::close(c->fd);
    delete c;
  }
}

// ---- startup ---------------------------------------------------------------------

int Server::create_listener(bool nonblock, std::string* err) {
  addrinfo hints;
  std::memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  const std::string port = std::to_string(cfg_.port);
  const char* host = (cfg_.bind.empty() || cfg_.bind == "*") ? nullptr : cfg_.bind.c_str();
  addrinfo* res = nullptr;
  int rc = getaddrinfo(host, port.c_str(), &hints, &res);
  if (rc != 0) {
    if (err) *err = "cannot resolve bind address '" + cfg_.bind + "': " + gai_strerror(rc);
    return -1;
  }
  int fd = -1;
  std::string last_err = "no usable address";
  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | (nonblock ? SOCK_NONBLOCK : 0),
                  ai->ai_protocol);
    if (fd < 0) {
      last_err = std::strerror(errno);
      continue;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ai->ai_family == AF_INET6) {
      int off = 0;
      ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    }
    if (::bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && ::listen(fd, 511) == 0) break;
    last_err = std::strerror(errno);
    ::close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0 && err) *err = "cannot listen on " + cfg_.bind + ":" + port + ": " + last_err;
  return fd;
}

bool Server::start(std::string* err) {
  log_set_level(cfg_.loglevel);

  // I/O backend ------------------------------------------------------------------
  std::string why;
  if (cfg_.backend == "epoll") {
    backend_ = make_epoll_backend(&why);
  } else if (cfg_.backend == "io_uring") {
    backend_ = make_uring_backend(&why);  // explicit request: no silent fallback
  } else if (cfg_.backend == "auto") {
    bool try_uring = kAutoPrefersUring;
#if defined(__ANDROID__)
    try_uring = false;  // seccomp on Android/Termux usually kills io_uring_setup
#endif
    if (try_uring) {
      backend_ = make_uring_backend(&why);
      if (!backend_)
        log_msg(LogLevel::Notice, "io_uring unavailable (%s); using epoll", why.c_str());
    }
    if (!backend_) backend_ = make_epoll_backend(&why);
  } else {
    *err = "unknown --backend '" + cfg_.backend + "' (expected auto, epoll or io_uring)";
    return false;
  }
  if (!backend_) {
    *err = "cannot initialise the " + cfg_.backend + " backend: " + why;
    return false;
  }

  // File descriptor budget --------------------------------------------------------
  rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rlim_t want = rl.rlim_max == RLIM_INFINITY ? 65536 : rl.rlim_max;
    if (rl.rlim_cur < want) {
      rlimit nl = rl;
      nl.rlim_cur = want;
      if (setrlimit(RLIMIT_NOFILE, &nl) == 0) getrlimit(RLIMIT_NOFILE, &rl);
    }
    const long usable = rl.rlim_cur > 64 ? static_cast<long>(rl.rlim_cur) - 32 : 32;
    if (cfg_.maxclients > usable) {
      log_msg(LogLevel::Warning, "maxclients reduced from %d to %ld (RLIMIT_NOFILE=%ld)",
              cfg_.maxclients, usable, static_cast<long>(rl.rlim_cur));
      cfg_.maxclients = static_cast<int>(usable);
    }
  }

  // Snapshot ------------------------------------------------------------------------
  {
    std::size_t n = 0;
    std::string e;
    const i64 t0 = mono_ms();
    if (!snapshot_load(db_, cfg_.dbfile, wall_ms(), &n, &e)) {
      *err = "refusing to start: cannot load " + cfg_.dbfile + ": " + e;
      return false;
    }
    if (n > 0)
      log_msg(LogLevel::Notice, "DB loaded from %s: %zu keys in %lld ms", cfg_.dbfile.c_str(), n,
              static_cast<long long>(mono_ms() - t0));
  }
  lastsave_s_ = wall_ms() / 1000;
  save_on_stop_ = !cfg_.save_rules.empty();

  // Listener --------------------------------------------------------------------------
  listen_fd_ = create_listener(backend_->nonblocking_sockets(), err);
  if (listen_fd_ < 0) return false;
  if (!backend_->add_listener(listen_fd_, this)) {
    *err = "cannot register the listening socket with the I/O backend";
    return false;
  }
  start_ms_ = mono_ms();
  now_ms_ = wall_ms();
  ops_sample_ms_ = start_ms_;
  log_msg(LogLevel::Notice, "memoriation %s ready on %s:%d (io backend: %s, pid %d)", kMnemoVersion,
          cfg_.bind.c_str(), cfg_.port, backend_->name(), static_cast<int>(getpid()));
  return true;
}

// ---- main loop -------------------------------------------------------------------

void Server::run() {
  Completion comps[256];
  next_cron_ms_ = mono_ms() + kCronMs;
  while (!stop_ && !g_stop_signal) {
    i64 wait_ms = next_cron_ms_ - mono_ms();
    if (wait_ms < 0) wait_ms = 0;
    if (!deferred_input_.empty()) wait_ms = 0;  // poll sockets between bounded continuation batches
    int n = backend_->wait(comps, 256, static_cast<int>(wait_ms));
    if (n < 0) {
      log_msg(LogLevel::Warning, "I/O backend failed, shutting down");
      break;
    }
    now_ms_ = wall_ms();
    for (int i = 0; i < n; ++i) dispatch(comps[i]);
    service_deferred_input();
    if (mono_ms() >= next_cron_ms_) {
      cron();
      next_cron_ms_ = mono_ms() + kCronMs;
    }
  }
  shutdown_sequence();
}

void Server::dispatch(const Completion& c) {
  switch (c.kind) {
    case OpKind::Accept: on_accept(c.res); break;
    case OpKind::Recv: on_recv(static_cast<Client*>(c.ctx), c.res); break;
    case OpKind::Send: on_send(static_cast<Client*>(c.ctx), c.res); break;
  }
}

void Server::on_accept(int res) {
  if (res < 0) {
    log_msg(LogLevel::Warning, "accept failed: %s", std::strerror(-res));
    return;
  }
  const int fd = res;
  if (draining_) {
    ::close(fd);
    return;
  }
  if (static_cast<int>(clients_.size()) >= cfg_.maxclients) {
    static const char msg[] = "-ERR max number of clients reached\r\n";
    ssize_t ignored = ::send(fd, msg, sizeof msg - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)ignored;
    ::close(fd);
    ++stats_.rejected;
    return;
  }
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  auto* c = new Client();
  c->fd = fd;
  c->id = ++next_client_id_;
  c->created_ms = c->last_ms = now_ms_;
  c->authed = cfg_.requirepass.empty();
  clients_.insert(c);
  ++stats_.connections;
  arm_recv(c);
}

// ---- per-client I/O ---------------------------------------------------------------

void Server::arm_recv(Client* c) {
  if (c->closing || c->recv_inflight || c->paused || c->input_yielded || c->close_after_reply) return;
  if (c->rbuf.readable() > kMaxQueryBuf) {
    add_error(c->out, "ERR Protocol error: query buffer limit exceeded");
    c->close_after_reply = true;
    flush_output(c);
    return;
  }
  const std::size_t have = c->rbuf.readable();
  std::size_t want = kReadChunk;
  if (c->parse_need > have) want = std::max(want, std::min(c->parse_need - have, kMaxReadStep));
  char* p = c->rbuf.prepare(want);
  backend_->submit_recv(c->fd, c, p, c->rbuf.writable());
  c->recv_inflight = true;
}

void Server::on_recv(Client* c, int res) {
  c->recv_inflight = false;
  if (c->closing) {
    maybe_free(c);
    return;
  }
  if (res <= 0) {  // EOF or error
    close_client(c);
    return;
  }
  c->rbuf.commit(static_cast<std::size_t>(res));
  stats_.bytes_in += static_cast<u64>(res);
  c->last_ms = now_ms_;
  process_input(c);
  if (c->input_yielded) queue_deferred_input(c);
  if (pending_out(c) > kOutHardBytes) {
    log_msg(LogLevel::Warning, "client %llu: output buffer limit exceeded, closing",
            static_cast<unsigned long long>(c->id));
    close_client(c);
    return;
  }
  if (!flush_output(c)) return;
  arm_recv(c);
}

bool Server::flush_output(Client* c) {
  if (c->closing || c->send_inflight) return true;
  if (c->send_off >= c->sending.size()) {
    c->sending.clear();
    c->send_off = 0;
    if (c->out.empty()) {
      if (c->close_after_reply) return !close_client(c);
      return true;
    }
    c->sending.swap(c->out);  // `out` is now the (empty) recycled buffer
  }
  backend_->submit_send(c->fd, c, c->sending.data() + c->send_off, c->sending.size() - c->send_off);
  c->send_inflight = true;
  return true;
}

void Server::on_send(Client* c, int res) {
  c->send_inflight = false;
  if (c->closing) {
    maybe_free(c);
    return;
  }
  if (res <= 0) {  // error, or a zero-byte send that would spin forever
    close_client(c);
    return;
  }
  stats_.bytes_out += static_cast<u64>(res);
  c->send_off += static_cast<std::size_t>(res);
  if (c->send_off >= c->sending.size()) {
    c->sending.clear();
    c->send_off = 0;
    if (c->sending.capacity() > (1u << 20)) std::string().swap(c->sending);
  }
  if (pending_out(c) < kOutResumeBytes) {
    if (c->paused) c->paused = false;
    // Resume buffered work only below the low-water mark. Yielded clients are
    // placed on the cooperative queue; ordinary paused clients get one pass.
    if (c->rbuf.readable() > 0 && !c->recv_inflight) {
      if (c->input_yielded) queue_deferred_input(c);
      else process_input(c);
      if (c->input_yielded) queue_deferred_input(c);
    }
  }
  if (pending_out(c) > kOutHardBytes) {
    log_msg(LogLevel::Warning, "client %llu: output buffer limit exceeded, closing",
            static_cast<unsigned long long>(c->id));
    close_client(c);
    return;
  }
  if (!flush_output(c)) return;
  arm_recv(c);
}

bool Server::close_client(Client* c) {
  if (c->closing) return false;
  c->closing = true;
  // shutdown() (not close) aborts in-flight operations on both backends and
  // sends the FIN even if a forked child still holds a copy of the fd.
  ::shutdown(c->fd, SHUT_RDWR);
  return maybe_free(c);
}

bool Server::maybe_free(Client* c) {
  if (!c->closing || c->recv_inflight || c->send_inflight) return false;
  if (c->deferred_input_queued) {
    auto it = std::find(deferred_input_.begin(), deferred_input_.end(), c);
    if (it != deferred_input_.end()) deferred_input_.erase(it);
    c->deferred_input_queued = false;
  }
  backend_->forget(c->fd);
  ::close(c->fd);
  clients_.erase(c);
  delete c;
  return true;
}

// ---- request processing -------------------------------------------------------------

void Server::process_input(Client* c) {
  c->input_yielded = false;
  std::size_t processed = 0;
  while (c->rbuf.readable() > 0 && !c->close_after_reply && !c->closing) {
    if (c->parse_need > c->rbuf.readable()) break;  // not enough bytes yet, skip the re-parse
    ParseOut po;
    ParseStatus st = parse_request(c->rbuf.rdata(), c->rbuf.readable(), argv_, po);
    if (st == ParseStatus::NeedMore) {
      c->parse_need = po.need;
      break;
    }
    c->parse_need = 0;
    if (st == ParseStatus::Error) {
      add_error(c->out, std::string("ERR Protocol error: ") + po.error);
      c->close_after_reply = true;
      break;
    }
    const bool has_command = !argv_.empty();
    if (has_command) execute(c);
    ++processed;  // count complete frames too, including empty/no-op requests
    c->rbuf.consume(po.consumed);
    if (c->out.size() >= kOutPauseBytes) {  // client is not reading its replies
      c->paused = true;
      break;
    }
    if (processed >= cfg_.max_commands_per_event) {
      if (c->rbuf.readable() > 0) {
        c->input_yielded = true;
        ++stats_.input_yields;
      }
      break;  // let other ready clients and housekeeping run
    }
  }
}

void Server::queue_deferred_input(Client* c) {
  if (!c || c->closing || !c->input_yielded || c->deferred_input_queued) return;
  c->deferred_input_queued = true;
  deferred_input_.push_back(c);
}

void Server::service_deferred_input() {
  // Each client receives at most one command quantum per visit. The queue is
  // round-robin: a long pipeline cannot starve sockets or other deferred work.
  for (std::size_t serviced = 0;
       serviced < kMaxDeferredClientsPerLoop && !deferred_input_.empty(); ++serviced) {
    Client* c = deferred_input_.front();
    deferred_input_.pop_front();
    c->deferred_input_queued = false;
    if (c->closing || !c->input_yielded) continue;
    // In-flight I/O owns the relevant buffers. The corresponding completion
    // will enqueue the client again when it is safe to continue.
    if (c->recv_inflight || c->send_inflight || pending_out(c) >= kOutResumeBytes) continue;

    process_input(c);
    if (pending_out(c) > kOutHardBytes) {
      log_msg(LogLevel::Warning, "client %llu: output buffer limit exceeded, closing",
              static_cast<unsigned long long>(c->id));
      close_client(c);
      continue;
    }
    if (!flush_output(c)) continue;  // may close the client after its final reply
    if (c->input_yielded && pending_out(c) == 0) queue_deferred_input(c);
    arm_recv(c);
  }
}

void Server::execute(Client* c) {
  const std::string_view name = argv_[0];
  const Command* cmd = nullptr;
  char lower[32];
  if (name.size() < sizeof lower) {
    for (std::size_t i = 0; i < name.size(); ++i) {
      char ch = name[i];
      lower[i] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch;
    }
    cmd = command_table().find(std::string_view(lower, name.size()));
  }
  if (!cmd) {
    std::string m = "ERR unknown command '";
    m.append(name.substr(0, 128));
    m += '\'';
    add_error(c->out, m);
    return;
  }
  if (!c->authed && !cmd->allow_unauthed) {
    add_error(c->out, "NOAUTH Authentication required.");
    return;
  }
  const std::size_t argc = argv_.size();
  const int ar = cmd->arity;
  if ((ar > 0 && argc != static_cast<std::size_t>(ar)) ||
      (ar < 0 && argc < static_cast<std::size_t>(-ar))) {
    add_error(c->out, std::string("ERR wrong number of arguments for '") + cmd->name + "' command");
    return;
  }
  ++stats_.commands;
  CmdCtx ctx{*this, *c, db_, c->out, argv_, now_ms_};
  cmd->fn(ctx);
}

// ---- housekeeping ---------------------------------------------------------------------

void Server::cron() {
  const i64 mono = mono_ms();
  if (mono - ops_sample_ms_ >= 1000) {
    ops_per_sec_ = (stats_.commands - ops_sample_cmds_) * 1000 /
                   static_cast<u64>(mono - ops_sample_ms_);
    ops_sample_cmds_ = stats_.commands;
    ops_sample_ms_ = mono;
  }
  db_.active_expire(now_ms_, 1000);
  if (child_pid_ < 0) {  // resizing during a fork would force needless copy-on-write
    db_.keys.rehash_for_us(1000);
    db_.expires.rehash_for_us(500);
  }
  reap_bgsave();
  maybe_autosave();
}

bool Server::save_sync(std::string* err) {
  if (child_pid_ > 0) {
    if (err) *err = "Background save already in progress";
    return false;
  }
  if (!snapshot_save(db_, cfg_.dbfile, err)) return false;
  dirty_ = 0;
  lastsave_s_ = wall_ms() / 1000;
  return true;
}

bool Server::bgsave(std::string* err) {
  if (child_pid_ > 0) {
    if (err) *err = "Background save already in progress";
    return false;
  }
  std::fflush(stderr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    if (err) *err = std::string("fork failed: ") + std::strerror(errno);
    return false;
  }
  if (pid == 0) {  // child: write the snapshot of the frozen copy-on-write image
    if (listen_fd_ >= 0) ::close(listen_fd_);
    std::string e;
    const bool ok = snapshot_save(db_, cfg_.dbfile, &e);
    if (!ok) log_msg(LogLevel::Warning, "Background save failed: %s", e.c_str());
    ::_exit(ok ? 0 : 1);
  }
  child_pid_ = pid;
  dirty_at_fork_ = dirty_;
  log_msg(LogLevel::Notice, "Background saving started by pid %d", static_cast<int>(pid));
  return true;
}

void Server::reap_bgsave() {
  if (child_pid_ <= 0) return;
  int status = 0;
  pid_t r = ::waitpid(child_pid_, &status, WNOHANG);
  if (r == 0) return;
  if (r == child_pid_ && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    lastsave_s_ = wall_ms() / 1000;
    dirty_ -= std::min(dirty_, dirty_at_fork_);
    log_msg(LogLevel::Notice, "Background saving terminated with success");
  } else {
    log_msg(LogLevel::Warning, "Background saving failed");
  }
  child_pid_ = -1;
}

void Server::maybe_autosave() {
  if (child_pid_ > 0 || cfg_.save_rules.empty()) return;
  const i64 mono = mono_ms();
  if (mono - last_bgsave_try_ms_ < 5000) return;  // back off after a failure
  const i64 now_s = wall_ms() / 1000;
  for (const SaveRule& r : cfg_.save_rules) {
    if (dirty_ >= r.changes && now_s - lastsave_s_ >= r.seconds) {
      log_msg(LogLevel::Notice, "%llu changes in %lld seconds. Saving...",
              static_cast<unsigned long long>(r.changes), static_cast<long long>(r.seconds));
      last_bgsave_try_ms_ = mono;
      std::string e;
      if (!bgsave(&e)) log_msg(LogLevel::Warning, "autosave failed: %s", e.c_str());
      break;
    }
  }
}

void Server::request_shutdown(bool save) {
  stop_ = true;
  save_on_stop_ = save;
}

// ---- shutdown -----------------------------------------------------------------------

void Server::drain_clients() {
  draining_ = true;
  std::vector<Client*> all(clients_.begin(), clients_.end());
  for (Client* c : all) close_client(c);
  Completion comps[64];
  const i64 deadline = mono_ms() + 1000;
  while (!clients_.empty() && mono_ms() < deadline) {
    int n = backend_->wait(comps, 64, 50);
    if (n < 0) break;
    for (int i = 0; i < n; ++i) dispatch(comps[i]);
  }
}

void Server::shutdown_sequence() {
  log_msg(LogLevel::Notice, "Shutting down...");
  if (child_pid_ > 0) {
    ::kill(child_pid_, SIGKILL);
    ::waitpid(child_pid_, nullptr, 0);
    ::unlink((cfg_.dbfile + ".tmp." + std::to_string(child_pid_)).c_str());
    child_pid_ = -1;
  }
  if (save_on_stop_) {
    std::string e;
    if (save_sync(&e))
      log_msg(LogLevel::Notice, "DB saved on disk");
    else
      log_msg(LogLevel::Warning, "Final save failed: %s", e.c_str());
  }
  drain_clients();
  if (listen_fd_ >= 0) {
    // Release the port right now. With io_uring the pending accept request holds
    // a reference to the listening socket, which would keep the port bound for a
    // moment after exit and make an immediate restart fail with EADDRINUSE.
    ::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  log_msg(LogLevel::Notice, "Bye.");
}

// ---- INFO ---------------------------------------------------------------------------

std::string Server::info(std::string_view section) {
  const bool all = section.empty() || ieq(section, "ALL") || ieq(section, "DEFAULT") ||
                   ieq(section, "EVERYTHING");
  std::string s;
  if (all || ieq(section, "SERVER")) {
    appendf(s, "# Server\r\nmnemo_version:%s\r\n", kMnemoVersion);
    appendf(s, "arch_bits:%d\r\nprocess_id:%d\r\ntcp_port:%d\r\n",
            static_cast<int>(sizeof(void*) * 8), static_cast<int>(getpid()), cfg_.port);
    appendf(s, "io_backend:%s\r\nuptime_in_seconds:%lld\r\n\r\n", backend_name(),
            static_cast<long long>(uptime_s()));
  }
  if (all || ieq(section, "CLIENTS")) {
    appendf(s, "# Clients\r\nconnected_clients:%zu\r\nmaxclients:%d\r\n\r\n", clients_.size(),
            cfg_.maxclients);
  }
  if (all || ieq(section, "MEMORY")) {
    appendf(s, "# Memory\r\nused_memory_rss_kb:%ld\r\n\r\n", rss_kb());
  }
  if (all || ieq(section, "PERSISTENCE")) {
    appendf(s,
            "# Persistence\r\nchanges_since_last_save:%llu\r\nbgsave_in_progress:%d\r\n"
            "last_save_time:%lld\r\n\r\n",
            static_cast<unsigned long long>(dirty_), child_pid_ > 0 ? 1 : 0,
            static_cast<long long>(lastsave_s_));
  }
  if (all || ieq(section, "STATS")) {
    appendf(s,
            "# Stats\r\ntotal_connections_received:%llu\r\nrejected_connections:%llu\r\n"
            "total_commands_processed:%llu\r\ninstantaneous_ops_per_sec:%llu\r\n"
            "total_net_input_bytes:%llu\r\ntotal_net_output_bytes:%llu\r\n"
            "event_loop_input_yields:%llu\r\nevent_loop_deferred_clients:%zu\r\nmax_commands_per_event:%zu\r\nexpired_keys:%llu\r\n"
            "keyspace_hits:%llu\r\nkeyspace_misses:%llu\r\n\r\n",
            static_cast<unsigned long long>(stats_.connections),
            static_cast<unsigned long long>(stats_.rejected),
            static_cast<unsigned long long>(stats_.commands),
            static_cast<unsigned long long>(ops_per_sec_),
            static_cast<unsigned long long>(stats_.bytes_in),
            static_cast<unsigned long long>(stats_.bytes_out),
            static_cast<unsigned long long>(stats_.input_yields), deferred_input_.size(),
            cfg_.max_commands_per_event, static_cast<unsigned long long>(db_.expired_total),
            static_cast<unsigned long long>(db_.hits),
            static_cast<unsigned long long>(db_.misses));
  }
  if (all || ieq(section, "KEYSPACE")) {
    s += "# Keyspace\r\n";
    if (db_.size() > 0)
      appendf(s, "db0:keys=%zu,expires=%zu\r\n", db_.size(), db_.expires.size());
    s += "\r\n";
  }
  return s;
}

}  // namespace mnemo
