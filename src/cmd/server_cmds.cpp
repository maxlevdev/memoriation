#include <string>
#include <utility>

#include "command.h"

namespace mnemo {

namespace {

void cmd_ping(CmdCtx& c) {
  if (c.argc() == 1) {
    add_simple(c.out, "PONG");
  } else if (c.argc() == 2) {
    add_bulk(c.out, c[1]);
  } else {
    add_error(c.out, "ERR wrong number of arguments for 'ping' command");
  }
}

void cmd_echo(CmdCtx& c) { add_bulk(c.out, c[1]); }

void cmd_quit(CmdCtx& c) {
  add_ok(c.out);
  c.cl.close_after_reply = true;
}

void cmd_select(CmdCtx& c) {
  auto n = parse_i64(c[1]);
  if (!n) {
    add_error(c.out, kErrNotInt);
    return;
  }
  if (*n != 0) {
    add_error(c.out, "ERR DB index is out of range (mnemo has a single keyspace)");
    return;
  }
  add_ok(c.out);
}

bool safe_equal(std::string_view a, std::string_view b) {  // constant time for equal lengths
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i)
    diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^
                                              static_cast<unsigned char>(b[i])));
  return diff == 0;
}

void cmd_auth(CmdCtx& c) {
  const std::string& pass = c.srv.config().requirepass;
  if (pass.empty()) {
    add_error(c.out, "ERR AUTH <password> called without any password configured");
    return;
  }
  if (c.argc() != 2) {  // the "AUTH user pass" form is not supported
    add_error(c.out, "ERR wrong number of arguments for 'auth' command");
    return;
  }
  if (safe_equal(c[1], pass)) {
    c.cl.authed = true;
    add_ok(c.out);
  } else {
    add_error(c.out, "WRONGPASS invalid password");
  }
}

void cmd_info(CmdCtx& c) {
  add_bulk(c.out, c.srv.info(c.argc() > 1 ? c[1] : std::string_view()));
}

void cmd_time(CmdCtx& c) {
  i64 ms = wall_ms();
  add_array(c.out, 2);
  add_bulk(c.out, std::to_string(ms / 1000));
  add_bulk(c.out, std::to_string((ms % 1000) * 1000));
}

void cmd_config(CmdCtx& c) {
  if (ieq(c[1], "GET") && c.argc() == 3) {
    Config& cfg = c.srv.config();
    std::string save;
    for (const SaveRule& r : cfg.save_rules) {
      if (!save.empty()) save += ' ';
      save += std::to_string(r.seconds) + " " + std::to_string(r.changes);
    }
    const std::pair<const char*, std::string> known[] = {
        {"port", std::to_string(cfg.port)},
        {"bind", cfg.bind},
        {"dbfilename", cfg.dbfile},
        {"maxclients", std::to_string(cfg.maxclients)},
        {"max-commands-per-event", std::to_string(cfg.max_commands_per_event)},
        {"databases", "1"},
        {"appendonly", "no"},
        {"save", save},
        {"io-backend", c.srv.backend_name()},
    };
    std::string lower_pat(c[2]);
    for (char& ch : lower_pat)
      if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
    std::size_t n = 0;
    for (const auto& kv : known)
      if (glob_match(lower_pat, kv.first)) ++n;
    add_array(c.out, n * 2);
    for (const auto& kv : known) {
      if (!glob_match(lower_pat, kv.first)) continue;
      add_bulk(c.out, kv.first);
      add_bulk(c.out, kv.second);
    }
  } else if (ieq(c[1], "RESETSTAT") && c.argc() == 2) {
    Stats& s = c.srv.stats();
    s.commands = s.bytes_in = s.bytes_out = s.connections = s.rejected = s.input_yields = 0;
    c.db.hits = c.db.misses = c.db.expired_total = 0;
    add_ok(c.out);
  } else {
    add_error(c.out, "ERR unsupported CONFIG subcommand (only GET and RESETSTAT)");
  }
}

void cmd_command(CmdCtx& c) {
  if (c.argc() >= 2 && ieq(c[1], "COUNT")) {
    add_int(c.out, static_cast<i64>(command_table().size()));
  } else {
    add_array(c.out, 0);  // COMMAND, COMMAND DOCS, ...: nothing to describe yet
  }
}

void cmd_client(CmdCtx& c) {
  if (ieq(c[1], "ID")) {
    add_int(c.out, static_cast<i64>(c.cl.id));
  } else if (ieq(c[1], "SETNAME") && c.argc() == 3) {
    c.cl.name.assign(c[2]);
    add_ok(c.out);
  } else if (ieq(c[1], "GETNAME")) {
    if (c.cl.name.empty())
      add_null(c.out);
    else
      add_bulk(c.out, c.cl.name);
  } else if (ieq(c[1], "SETINFO")) {
    add_ok(c.out);  // modern client libraries announce themselves with this
  } else if (ieq(c[1], "LIST")) {
    std::string text;
    for (const Client* cl : c.srv.clients()) {
      text += "id=" + std::to_string(cl->id) + " fd=" + std::to_string(cl->fd) +
              " age=" + std::to_string((c.now - cl->created_ms) / 1000) +
              " idle=" + std::to_string((c.now - cl->last_ms) / 1000) + " name=" + cl->name + "\n";
    }
    add_bulk(c.out, text);
  } else {
    add_error(c.out, "ERR unknown subcommand for CLIENT");
  }
}

void cmd_save(CmdCtx& c) {
  std::string err;
  if (c.srv.save_sync(&err))
    add_ok(c.out);
  else
    add_error(c.out, "ERR " + err);
}

void cmd_bgsave(CmdCtx& c) {
  std::string err;
  if (c.srv.bgsave(&err))
    add_simple(c.out, "Background saving started");
  else
    add_error(c.out, "ERR " + err);
}

void cmd_lastsave(CmdCtx& c) { add_int(c.out, c.srv.lastsave()); }

void cmd_shutdown(CmdCtx& c) {
  bool save = !c.srv.config().save_rules.empty();
  if (c.argc() > 2) {
    add_error(c.out, kErrSyntax);
    return;
  }
  if (c.argc() == 2) {
    if (ieq(c[1], "SAVE"))
      save = true;
    else if (ieq(c[1], "NOSAVE"))
      save = false;
    else {
      add_error(c.out, kErrSyntax);
      return;
    }
  }
  c.srv.request_shutdown(save);
  c.cl.close_after_reply = true;  // like Redis: no reply on a successful shutdown
}

}  // namespace

void register_server_commands(CommandTable& t) {
  t.add("ping", -1, cmd_ping);
  t.add("echo", 2, cmd_echo);
  t.add("quit", -1, cmd_quit, true);
  t.add("auth", -2, cmd_auth, true);
  t.add("select", 2, cmd_select);
  t.add("info", -1, cmd_info);
  t.add("time", 1, cmd_time);
  t.add("config", -2, cmd_config);
  t.add("command", -1, cmd_command);
  t.add("client", -2, cmd_client);
  t.add("save", 1, cmd_save);
  t.add("bgsave", -1, cmd_bgsave);
  t.add("lastsave", 1, cmd_lastsave);
  t.add("shutdown", -1, cmd_shutdown);
}

}  // namespace mnemo
