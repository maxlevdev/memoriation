#include <algorithm>

#include "command.h"

namespace mnemo {

namespace {

// Finds a list, creating it when `create`. Returns nullptr after writing an
// error reply if the key holds another type, or (when !create) if it is absent
// (in which case *missing is set and nothing is written).
Object* get_list(CmdCtx& c, bool create, bool* missing) {
  *missing = false;
  Object* o = c.db.find(c[1], c.now);
  if (!o) {
    if (!create) {
      *missing = true;
      return nullptr;
    }
    return c.db.set(c[1], Object::make_list());
  }
  if (o->type() != Object::Type::List) {
    add_error(c.out, kErrWrongType);
    return nullptr;
  }
  return o;
}

void push_generic(CmdCtx& c, bool left) {
  bool missing = false;
  Object* o = get_list(c, true, &missing);
  if (!o) return;
  ListValue& l = o->list();
  for (std::size_t i = 2; i < c.argc(); ++i) {
    if (left)
      l.emplace_front(c[i]);
    else
      l.emplace_back(c[i]);
  }
  c.srv.dirty(c.argc() - 2);
  add_int(c.out, static_cast<i64>(l.size()));
}
void cmd_lpush(CmdCtx& c) { push_generic(c, true); }
void cmd_rpush(CmdCtx& c) { push_generic(c, false); }

void pop_generic(CmdCtx& c, bool left) {
  const bool counted = c.argc() == 3;
  if (c.argc() > 3) {
    add_error(c.out, "ERR wrong number of arguments for command");
    return;
  }
  i64 count = 1;
  if (counted) {
    auto n = parse_i64(c[2]);
    if (!n || *n < 0) {
      add_error(c.out, "ERR value is out of range, must be positive");
      return;
    }
    count = *n;
  }
  bool missing = false;
  Object* o = get_list(c, false, &missing);
  if (!o) {
    if (missing) {
      if (counted)
        add_null_array(c.out);
      else
        add_null(c.out);
    }
    return;
  }
  ListValue& l = o->list();
  const std::size_t take = std::min<std::size_t>(static_cast<std::size_t>(count), l.size());
  if (counted) add_array(c.out, take);
  for (std::size_t i = 0; i < take; ++i) {
    if (left) {
      add_bulk(c.out, l.front());
      l.pop_front();
    } else {
      add_bulk(c.out, l.back());
      l.pop_back();
    }
  }
  if (take > 0) c.srv.dirty(take);
  if (l.empty()) c.db.remove(c[1]);
  else if (!counted && take == 0) add_null(c.out);
}
void cmd_lpop(CmdCtx& c) { pop_generic(c, true); }
void cmd_rpop(CmdCtx& c) { pop_generic(c, false); }

void cmd_llen(CmdCtx& c) {
  bool missing = false;
  Object* o = get_list(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  add_int(c.out, static_cast<i64>(o->list().size()));
}

void cmd_lrange(CmdCtx& c) {
  auto s = parse_i64(c[2]);
  auto e = parse_i64(c[3]);
  if (!s || !e) {
    add_error(c.out, kErrNotInt);
    return;
  }
  bool missing = false;
  Object* o = get_list(c, false, &missing);
  if (!o) {
    if (missing) add_array(c.out, 0);
    return;
  }
  ListValue& l = o->list();
  const i64 len = static_cast<i64>(l.size());
  i64 start = *s, stop = *e;
  if (start < 0) start += len;
  if (stop < 0) stop += len;
  if (start < 0) start = 0;
  if (start >= len || start > stop) {
    add_array(c.out, 0);
    return;
  }
  if (stop >= len) stop = len - 1;
  add_array(c.out, static_cast<std::size_t>(stop - start + 1));
  for (i64 i = start; i <= stop; ++i) add_bulk(c.out, l[static_cast<std::size_t>(i)]);
}

void cmd_lindex(CmdCtx& c) {
  auto idx = parse_i64(c[2]);
  if (!idx) {
    add_error(c.out, kErrNotInt);
    return;
  }
  bool missing = false;
  Object* o = get_list(c, false, &missing);
  if (!o) {
    if (missing) add_null(c.out);
    return;
  }
  ListValue& l = o->list();
  i64 i = *idx;
  if (i < 0) i += static_cast<i64>(l.size());
  if (i < 0 || i >= static_cast<i64>(l.size()))
    add_null(c.out);
  else
    add_bulk(c.out, l[static_cast<std::size_t>(i)]);
}

}  // namespace

void register_list_commands(CommandTable& t) {
  t.add("lpush", -3, cmd_lpush);
  t.add("rpush", -3, cmd_rpush);
  t.add("lpop", -2, cmd_lpop);
  t.add("rpop", -2, cmd_rpop);
  t.add("llen", 2, cmd_llen);
  t.add("lrange", 4, cmd_lrange);
  t.add("lindex", 3, cmd_lindex);
}

}  // namespace mnemo
