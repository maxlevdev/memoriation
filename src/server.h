// Server: single-threaded event loop that owns the keyspace and every client.
//
//   wait() -> completions -> on_accept / on_recv / on_send
//   on_recv: parse every complete request in the buffer, run it, append the
//            reply to the client's output buffer, then flush + re-arm recv.
//
// Everything below runs on one thread, so commands need no locking.
#pragma once

#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/io_backend.h"
#include "net/buffer.h"
#include "store/db.h"
#include "util.h"

namespace mnemo {

constexpr const char* kMnemoVersion = "0.3.0";

struct SaveRule {
  i64 seconds;
  u64 changes;
};

struct Config {
  std::string bind = "127.0.0.1";
  int port = 6380;
  std::string backend = "auto";  // auto | epoll | io_uring
  std::string dbfile = "dump.mnemo";
  std::vector<SaveRule> save_rules;  // e.g. {60, 1000}: save if >=1000 changes in 60 s
  int maxclients = 10000;
  std::size_t max_commands_per_event = 128;
  std::string requirepass;
  LogLevel loglevel = LogLevel::Notice;
};

struct Stats {
  u64 connections = 0;  // accepted since start
  u64 rejected = 0;     // refused because of maxclients
  u64 commands = 0;
  u64 bytes_in = 0;
  u64 bytes_out = 0;
  u64 input_yields = 0;  // times a client yielded after exhausting its command quantum
};

struct Client {
  int fd = -1;
  u64 id = 0;

  ByteBuf rbuf;                 // received, not yet parsed
  std::size_t parse_need = 0;   // parser hint: bytes needed before re-parsing is useful

  std::string out;              // replies being accumulated
  std::string sending;          // the batch currently handed to the backend
  std::size_t send_off = 0;

  bool recv_inflight = false;
  bool send_inflight = false;
  bool closing = false;           // torn down as soon as no operation is in flight
  bool close_after_reply = false; // flush pending replies, then close
  bool paused = false;            // output backlog: stop reading until it drains
  bool input_yielded = false;     // buffered commands remain; do not arm recv into the buffer
  bool deferred_input_queued = false;  // membership in Server::deferred_input_
  bool authed = false;

  std::string name;
  i64 created_ms = 0;
  i64 last_ms = 0;
};

class Server {
 public:
  explicit Server(Config cfg);
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // SIGINT/SIGTERM request a graceful stop; SIGPIPE is ignored.
  static void install_signal_handlers();

  bool start(std::string* err);
  void run();

  // ---- API used by the command layer ----------------------------------------
  Db& db() { return db_; }
  Stats& stats() { return stats_; }
  Config& config() { return cfg_; }
  const std::unordered_set<Client*>& clients() const { return clients_; }
  const char* backend_name() const { return backend_ ? backend_->name() : "none"; }
  void dirty(u64 n = 1) { dirty_ += n; }
  i64 lastsave() const { return lastsave_s_; }
  bool save_sync(std::string* err);
  bool bgsave(std::string* err);
  void request_shutdown(bool save);
  std::string info(std::string_view section);
  i64 uptime_s() const { return (mono_ms() - start_ms_) / 1000; }

 private:
  void dispatch(const Completion& c);
  void on_accept(int res);
  void on_recv(Client* c, int res);
  void on_send(Client* c, int res);

  void process_input(Client* c);
  void queue_deferred_input(Client* c);
  void service_deferred_input();
  void execute(Client* c);
  // Returns false if the client was destroyed (it must not be touched afterwards).
  bool flush_output(Client* c);
  void arm_recv(Client* c);
  // Both return true when the Client object has been freed.
  bool close_client(Client* c);
  bool maybe_free(Client* c);
  std::size_t pending_out(const Client* c) const {
    return c->out.size() + (c->sending.size() - c->send_off);
  }

  void cron();
  void reap_bgsave();
  void maybe_autosave();
  void shutdown_sequence();
  void drain_clients();
  int create_listener(bool nonblock, std::string* err);

  Config cfg_;
  Db db_;
  Stats stats_;
  std::unique_ptr<IoBackend> backend_;
  std::unordered_set<Client*> clients_;
  std::deque<Client*> deferred_input_;  // bounded cooperative continuation queue
  std::vector<std::string_view> argv_;  // reused for every parsed request

  int listen_fd_ = -1;
  u64 next_client_id_ = 0;
  i64 now_ms_ = 0;      // wall clock cached once per loop iteration
  i64 start_ms_ = 0;
  i64 next_cron_ms_ = 0;
  bool stop_ = false;
  bool draining_ = false;
  bool save_on_stop_ = false;

  // persistence
  u64 dirty_ = 0;
  u64 dirty_at_fork_ = 0;
  i64 lastsave_s_ = 0;
  int child_pid_ = -1;
  i64 last_bgsave_try_ms_ = 0;

  // stats sampling
  i64 ops_sample_ms_ = 0;
  u64 ops_sample_cmds_ = 0;
  u64 ops_per_sec_ = 0;
};

}  // namespace mnemo
