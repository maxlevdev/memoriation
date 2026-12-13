#include "command.h"

namespace mnemo {

namespace {

// Same contract as in lists.cpp: nullptr + error written on a type clash;
// nullptr + *missing when absent and !create.
Object* get_hash(CmdCtx& c, bool create, bool* missing) {
  *missing = false;
  Object* o = c.db.find(c[1], c.now);
  if (!o) {
    if (!create) {
      *missing = true;
      return nullptr;
    }
    return c.db.set(c[1], Object::make_hash());
  }
  if (o->type() != Object::Type::Hash) {
    add_error(c.out, kErrWrongType);
    return nullptr;
  }
  return o;
}

void drop_if_empty(CmdCtx& c, Object* o) {
  if (o->hash().empty()) c.db.remove(c[1]);
}

i64 hset_pairs(CmdCtx& c, HashValue& h) {
  i64 added = 0;
  for (std::size_t i = 2; i + 1 < c.argc(); i += 2) {
    auto [slot, inserted] = h.try_emplace(c[i], std::string(c[i + 1]));
    if (inserted)
      ++added;
    else
      slot->assign(c[i + 1]);
  }
  return added;
}

void cmd_hset(CmdCtx& c) {
  if (c.argc() % 2 != 0) {
    add_error(c.out, "ERR wrong number of arguments for 'hset' command");
    return;
  }
  bool missing = false;
  Object* o = get_hash(c, true, &missing);
  if (!o) return;
  i64 added = hset_pairs(c, o->hash());
  c.srv.dirty();
  add_int(c.out, added);
}

void cmd_hmset(CmdCtx& c) {
  if (c.argc() % 2 != 0) {
    add_error(c.out, "ERR wrong number of arguments for 'hmset' command");
    return;
  }
  bool missing = false;
  Object* o = get_hash(c, true, &missing);
  if (!o) return;
  hset_pairs(c, o->hash());
  c.srv.dirty();
  add_ok(c.out);
}

void cmd_hget(CmdCtx& c) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o) {
    if (missing) add_null(c.out);
    return;
  }
  std::string* v = o->hash().find(c[2]);
  if (v)
    add_bulk(c.out, *v);
  else
    add_null(c.out);
}

void cmd_hmget(CmdCtx& c) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o && !missing) return;
  add_array(c.out, c.argc() - 2);
  for (std::size_t i = 2; i < c.argc(); ++i) {
    std::string* v = o ? o->hash().find(c[i]) : nullptr;
    if (v)
      add_bulk(c.out, *v);
    else
      add_null(c.out);
  }
}

void cmd_hdel(CmdCtx& c) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  i64 n = 0;
  for (std::size_t i = 2; i < c.argc(); ++i)
    if (o->hash().erase(c[i])) ++n;
  if (n > 0) c.srv.dirty(static_cast<u64>(n));
  drop_if_empty(c, o);
  add_int(c.out, n);
}

void cmd_hexists(CmdCtx& c) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  add_int(c.out, o->hash().find(c[2]) ? 1 : 0);
}

void cmd_hlen(CmdCtx& c) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  add_int(c.out, static_cast<i64>(o->hash().size()));
}

// mode: 0 = fields and values, 1 = fields, 2 = values
void dump_generic(CmdCtx& c, int mode) {
  bool missing = false;
  Object* o = get_hash(c, false, &missing);
  if (!o) {
    if (missing) add_array(c.out, 0);
    return;
  }
  HashValue& h = o->hash();
  add_array(c.out, mode == 0 ? h.size() * 2 : h.size());
  h.for_each([&](const std::string& f, std::string& v) {
    if (mode != 2) add_bulk(c.out, f);
    if (mode != 1) add_bulk(c.out, v);
  });
}
void cmd_hgetall(CmdCtx& c) { dump_generic(c, 0); }
void cmd_hkeys(CmdCtx& c) { dump_generic(c, 1); }
void cmd_hvals(CmdCtx& c) { dump_generic(c, 2); }

void cmd_hincrby(CmdCtx& c) {
  auto d = parse_i64(c[3]);
  if (!d) {
    add_error(c.out, kErrNotInt);
    return;
  }
  bool missing = false;
  Object* o = get_hash(c, true, &missing);
  if (!o) return;
  HashValue& h = o->hash();
  i64 cur = 0;
  std::string* v = h.find(c[2]);
  if (v) {
    auto p = parse_i64(*v);
    if (!p) {
      add_error(c.out, "ERR hash value is not an integer");
      return;
    }
    cur = *p;
  }
  i64 res = 0;
  if (__builtin_add_overflow(cur, *d, &res)) {
    add_error(c.out, "ERR increment or decrement would overflow");
    return;
  }
  std::string txt = std::to_string(res);
  if (v)
    *v = std::move(txt);
  else
    h.try_emplace(c[2], std::move(txt));
  c.srv.dirty();
  add_int(c.out, res);
}

}  // namespace

void register_hash_commands(CommandTable& t) {
  t.add("hset", -4, cmd_hset);
  t.add("hmset", -4, cmd_hmset);
  t.add("hget", 3, cmd_hget);
  t.add("hmget", -3, cmd_hmget);
  t.add("hdel", -3, cmd_hdel);
  t.add("hexists", 3, cmd_hexists);
  t.add("hlen", 2, cmd_hlen);
  t.add("hgetall", 2, cmd_hgetall);
  t.add("hkeys", 2, cmd_hkeys);
  t.add("hvals", 2, cmd_hvals);
  t.add("hincrby", 4, cmd_hincrby);
}

}  // namespace mnemo
