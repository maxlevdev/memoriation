#include <charconv>
#include <limits>

#include "command.h"

namespace mnemo {

namespace {

inline bool is_string(const Object& o) { return o.type() == Object::Type::String; }

// Converts an EX/PX style amount into an absolute expiry. On failure an error
// reply has been written and false is returned.
bool expire_to_abs(CmdCtx& c, std::string_view text, bool seconds, const char* cmd, i64* at_ms) {
  auto v = parse_i64(text);
  if (!v) {
    add_error(c.out, kErrNotInt);
    return false;
  }
  auto bad = [&] {
    add_error(c.out, std::string("ERR invalid expire time in '") + cmd + "' command");
    return false;
  };
  if (*v <= 0) return bad();
  i64 ms = *v;
  if (seconds) {
    if (ms > std::numeric_limits<i64>::max() / 1000) return bad();
    ms *= 1000;
  }
  if (ms > std::numeric_limits<i64>::max() - c.now) return bad();
  *at_ms = c.now + ms;
  return true;
}

void cmd_get(CmdCtx& c) {
  Object* o = c.db.find_read(c[1], c.now);
  if (!o) {
    add_null(c.out);
    return;
  }
  if (!is_string(*o)) {
    add_error(c.out, kErrWrongType);
    return;
  }
  add_bulk(c.out, o->str());
}

void cmd_set(CmdCtx& c) {
  bool nx = false, xx = false, keepttl = false, has_exp = false;
  i64 at_ms = 0;
  for (std::size_t i = 3; i < c.argc(); ++i) {
    std::string_view a = c[i];
    if (ieq(a, "NX") && !xx) {
      nx = true;
    } else if (ieq(a, "XX") && !nx) {
      xx = true;
    } else if (ieq(a, "KEEPTTL") && !has_exp) {
      keepttl = true;
    } else if ((ieq(a, "EX") || ieq(a, "PX")) && i + 1 < c.argc() && !has_exp && !keepttl) {
      if (!expire_to_abs(c, c[i + 1], ieq(a, "EX"), "set", &at_ms)) return;
      has_exp = true;
      ++i;
    } else {
      add_error(c.out, kErrSyntax);
      return;
    }
  }
  if (nx || xx) {
    const bool exists = c.db.find(c[1], c.now) != nullptr;
    if ((nx && exists) || (xx && !exists)) {
      add_null(c.out);
      return;
    }
  }
  c.db.set(c[1], Object::make_string(c[2]), keepttl);
  if (has_exp) c.db.set_expire(c[1], at_ms);
  c.srv.dirty();
  add_ok(c.out);
}

void cmd_setnx(CmdCtx& c) {
  if (c.db.find(c[1], c.now)) {
    add_int(c.out, 0);
    return;
  }
  c.db.set(c[1], Object::make_string(c[2]));
  c.srv.dirty();
  add_int(c.out, 1);
}

void setex_generic(CmdCtx& c, bool seconds, const char* name) {
  i64 at_ms = 0;
  if (!expire_to_abs(c, c[2], seconds, name, &at_ms)) return;
  c.db.set(c[1], Object::make_string(c[3]));
  c.db.set_expire(c[1], at_ms);
  c.srv.dirty();
  add_ok(c.out);
}
void cmd_setex(CmdCtx& c) { setex_generic(c, true, "setex"); }
void cmd_psetex(CmdCtx& c) { setex_generic(c, false, "psetex"); }

void cmd_mset(CmdCtx& c) {
  if (c.argc() % 2 != 1) {
    add_error(c.out, "ERR wrong number of arguments for 'mset' command");
    return;
  }
  for (std::size_t i = 1; i + 1 < c.argc(); i += 2) {
    c.db.set(c[i], Object::make_string(c[i + 1]));
    c.srv.dirty();
  }
  add_ok(c.out);
}

void cmd_mget(CmdCtx& c) {
  add_array(c.out, c.argc() - 1);
  for (std::size_t i = 1; i < c.argc(); ++i) {
    Object* o = c.db.find_read(c[i], c.now);
    if (o && is_string(*o))
      add_bulk(c.out, o->str());
    else
      add_null(c.out);
  }
}

void incr_generic(CmdCtx& c, i64 delta) {
  Object* o = c.db.find(c[1], c.now);
  i64 cur = 0;
  if (o) {
    if (!is_string(*o)) {
      add_error(c.out, kErrWrongType);
      return;
    }
    auto v = parse_i64(o->str());
    if (!v) {
      add_error(c.out, kErrNotInt);
      return;
    }
    cur = *v;
  }
  i64 res = 0;
  if (__builtin_add_overflow(cur, delta, &res)) {
    add_error(c.out, "ERR increment or decrement would overflow");
    return;
  }
  char buf[24];
  auto r = std::to_chars(buf, buf + sizeof buf, res);
  std::string_view txt(buf, static_cast<std::size_t>(r.ptr - buf));
  if (o)
    o->str().assign(txt);
  else
    c.db.set(c[1], Object::make_string(txt));
  c.srv.dirty();
  add_int(c.out, res);
}

void cmd_incr(CmdCtx& c) { incr_generic(c, 1); }
void cmd_decr(CmdCtx& c) { incr_generic(c, -1); }
void cmd_incrby(CmdCtx& c) {
  auto d = parse_i64(c[2]);
  if (!d) {
    add_error(c.out, kErrNotInt);
    return;
  }
  incr_generic(c, *d);
}
void cmd_decrby(CmdCtx& c) {
  auto d = parse_i64(c[2]);
  if (!d || *d == std::numeric_limits<i64>::min()) {
    add_error(c.out, kErrNotInt);
    return;
  }
  incr_generic(c, -*d);
}

void cmd_append(CmdCtx& c) {
  Object* o = c.db.find(c[1], c.now);
  if (!o) {
    c.db.set(c[1], Object::make_string(c[2]));
    c.srv.dirty();
    add_int(c.out, static_cast<i64>(c[2].size()));
    return;
  }
  if (!is_string(*o)) {
    add_error(c.out, kErrWrongType);
    return;
  }
  o->str().append(c[2]);
  c.srv.dirty();
  add_int(c.out, static_cast<i64>(o->str().size()));
}

void cmd_strlen(CmdCtx& c) {
  Object* o = c.db.find_read(c[1], c.now);
  if (!o) {
    add_int(c.out, 0);
    return;
  }
  if (!is_string(*o)) {
    add_error(c.out, kErrWrongType);
    return;
  }
  add_int(c.out, static_cast<i64>(o->str().size()));
}

}  // namespace

void register_string_commands(CommandTable& t) {
  t.add("get", 2, cmd_get);
  t.add("set", -3, cmd_set);
  t.add("setnx", 3, cmd_setnx);
  t.add("setex", 4, cmd_setex);
  t.add("psetex", 4, cmd_psetex);
  t.add("mset", -3, cmd_mset);
  t.add("mget", -2, cmd_mget);
  t.add("incr", 2, cmd_incr);
  t.add("decr", 2, cmd_decr);
  t.add("incrby", 3, cmd_incrby);
  t.add("decrby", 3, cmd_decrby);
  t.add("append", 3, cmd_append);
  t.add("strlen", 2, cmd_strlen);
}

}  // namespace mnemo
