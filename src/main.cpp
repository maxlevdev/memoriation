// memoriation-server entry point: command-line parsing only.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "server.h"

namespace {

void usage(FILE* f) {
  std::fprintf(f,
      "memoriation-server %s - a compact RESP2-oriented in-memory data server\n\n"
      "Usage: memoriation-server [options]\n\n"
      "  -p, --port N            TCP port (default 6380)\n"
      "      --bind ADDR         address to listen on (default 127.0.0.1; use '*' for all)\n"
      "      --backend NAME      auto | epoll | io_uring (default auto)\n"
      "      --dbfile PATH       snapshot file (default dump.mnemo)\n"
      "      --save SECS:CHANGES auto-snapshot rule, repeatable (e.g. --save 60:1000)\n"
      "      --maxclients N      connection limit (default 10000)\n"
      "      --max-commands-per-event N  per-client fairness quantum (default 128)\n"
      "      --requirepass PASS  require AUTH (or set MNEMO_REQUIREPASS in the environment)\n"
      "      --loglevel LEVEL    debug | notice | warning (default notice)\n"
      "  -v, --version           print version and exit\n"
      "  -h, --help              print this help and exit\n",
      mnemo::kMnemoVersion);
}

[[noreturn]] void die(const std::string& msg) {
  std::fprintf(stderr, "memoriation-server: %s (try --help)\n", msg.c_str());
  std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
  mnemo::Config cfg;
  if (const char* env = std::getenv("MNEMO_REQUIREPASS")) cfg.requirepass = env;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    std::string inline_val;
    bool has_inline = false;
    if (a.rfind("--", 0) == 0) {
      auto eq = a.find('=');
      if (eq != std::string::npos) {
        inline_val = a.substr(eq + 1);
        a = a.substr(0, eq);
        has_inline = true;
      }
    }
    auto value = [&]() -> std::string {
      if (has_inline) return inline_val;
      if (i + 1 >= argc) die("missing value for " + a);
      return argv[++i];
    };

    if (a == "-h" || a == "--help") {
      usage(stdout);
      return 0;
    } else if (a == "-v" || a == "--version") {
      std::printf("memoriation-server %s\n", mnemo::kMnemoVersion);
      return 0;
    } else if (a == "-p" || a == "--port") {
      std::string v = value();
      char* end = nullptr;
      long p = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end != '\0' || p < 1 || p > 65535) die("invalid port '" + v + "'");
      cfg.port = static_cast<int>(p);
    } else if (a == "--bind") {
      cfg.bind = value();
    } else if (a == "--backend") {
      cfg.backend = value();
    } else if (a == "--dbfile") {
      cfg.dbfile = value();
    } else if (a == "--save") {
      std::string v = value();
      auto colon = v.find(':');
      if (colon == std::string::npos) die("--save expects SECS:CHANGES, got '" + v + "'");
      const std::string sec_text = v.substr(0, colon);
      const std::string change_text = v.substr(colon + 1);
      char* sec_end = nullptr;
      char* change_end = nullptr;
      errno = 0;
      long secs = std::strtol(sec_text.c_str(), &sec_end, 10);
      const bool sec_ok = !sec_text.empty() && *sec_end == '\0' && errno == 0 && secs > 0;
      errno = 0;
      long chg = std::strtol(change_text.c_str(), &change_end, 10);
      const bool change_ok = !change_text.empty() && *change_end == '\0' && errno == 0 && chg > 0;
      if (!sec_ok || !change_ok) die("--save expects positive integer SECS:CHANGES, got '" + v + "'");
      cfg.save_rules.push_back({secs, static_cast<mnemo::u64>(chg)});
    } else if (a == "--maxclients") {
      std::string v = value();
      char* end = nullptr;
      long n = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end != '\0' || n < 1 || n > 1000000)
        die("invalid maxclients '" + v + "'");
      cfg.maxclients = static_cast<int>(n);
    } else if (a == "--max-commands-per-event") {
      std::string v = value();
      char* end = nullptr;
      long n = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end != '\0' || n < 1 || n > 65536)
        die("invalid max-commands-per-event '" + v + "' (expected 1..65536)");
      cfg.max_commands_per_event = static_cast<std::size_t>(n);
    } else if (a == "--requirepass") {
      cfg.requirepass = value();
    } else if (a == "--loglevel") {
      std::string v = value();
      if (v == "debug") cfg.loglevel = mnemo::LogLevel::Debug;
      else if (v == "notice") cfg.loglevel = mnemo::LogLevel::Notice;
      else if (v == "warning") cfg.loglevel = mnemo::LogLevel::Warning;
      else die("invalid loglevel '" + v + "'");
    } else {
      die("unknown option '" + a + "'");
    }
  }

  mnemo::rand_init();
  mnemo::Server::install_signal_handlers();
  mnemo::Server server(cfg);
  std::string err;
  if (!server.start(&err)) {
    std::fprintf(stderr, "memoriation-server: %s\n", err.c_str());
    return 1;
  }
  server.run();
  return 0;
}
