// mnemo-server entry point: command-line parsing only.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "server.h"

namespace {

void usage(FILE* f) {
  std::fprintf(f,
      "mnemo-server %s - a small, fast, Redis-compatible in-memory data server\n\n"
      "Usage: mnemo-server [options]\n\n"
      "  -p, --port N            TCP port (default 6380)\n"
      "      --bind ADDR         address to listen on (default 127.0.0.1; use '*' for all)\n"
      "      --backend NAME      auto | epoll | io_uring (default auto)\n"
      "      --dbfile PATH       snapshot file (default dump.mnemo)\n"
      "      --save SECS:CHANGES auto-snapshot rule, repeatable (e.g. --save 60:1000)\n"
      "      --maxclients N      connection limit (default 10000)\n"
      "      --requirepass PASS  require AUTH (or set MNEMO_REQUIREPASS in the environment)\n"
      "      --loglevel LEVEL    debug | notice | warning (default notice)\n"
      "  -v, --version           print version and exit\n"
      "  -h, --help              print this help and exit\n",
      mnemo::kMnemoVersion);
}

[[noreturn]] void die(const std::string& msg) {
  std::fprintf(stderr, "mnemo-server: %s (try --help)\n", msg.c_str());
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
      std::printf("mnemo-server %s\n", mnemo::kMnemoVersion);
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
      long secs = std::strtol(v.substr(0, colon).c_str(), nullptr, 10);
      long chg = std::strtol(v.substr(colon + 1).c_str(), nullptr, 10);
      if (secs < 1 || chg < 1) die("--save expects positive numbers, got '" + v + "'");
      cfg.save_rules.push_back({secs, static_cast<mnemo::u64>(chg)});
    } else if (a == "--maxclients") {
      std::string v = value();
      long n = std::strtol(v.c_str(), nullptr, 10);
      if (n < 1) die("invalid maxclients '" + v + "'");
      cfg.maxclients = static_cast<int>(n);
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
    std::fprintf(stderr, "mnemo-server: %s\n", err.c_str());
    return 1;
  }
  server.run();
  return 0;
}
