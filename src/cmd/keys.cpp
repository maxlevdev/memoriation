#include <algorithm>
#include <charconv>
#include <limits>

#include "command.h"

namespace mnemo {

namespace {

void cmd_del(CmdCtx& c) {
  i64 n = 0;
  for (std::size_t i = 1; i < c.argc(); ++i) {
    if (c.db.find(c[i], c.now) && c.db.remove(c[i])) {
      ++n;
      c.srv.dirty();
    }
  }
  add_int(c.out, n);
}

void cmd_exists(CmdCtx& c) {
  i64 n = 0;
  for (std::size_t i = 1; i < c.argc(); ++i)
    if (c.db.find_read(c[i], c.now)) ++n;
  add_int(c.out, n);
}

void expire_generic(CmdCtx& c, i64 unit_ms) {
  auto v = parse_i64(c[2]);
  if (!v) {
    add_error(c.out, kErrNotInt);
    return;
  }
  if (!c.db.find(c[1], c.now)) {
    add_int(c.out, 0);
    return;
  }
  i64 ms = 0, at = 0;
  if (__builtin_mul_overflow(*v, unit_ms, &ms) || __builtin_add_overflow(ms, c.now, &at)) {
    add_error(c.out, "ERR invalid expire time in 'expire' command");
    return;
  }
  if (at <= c.now) {  // already in the past: the key dies immediately
    c.db.remove(c[1]);
  } else {
    c.db.set_expire(c[1], at);
  }
  c.srv.dirty();
  add_int(c.out, 1);
}
void cmd_expire(CmdCtx& c) { expire_generic(c, 1000); }
void cmd_pexpire(CmdCtx& c) { expire_generic(c, 1); }

void ttl_generic(CmdCtx& c, bool in_ms) {
  if (!c.db.find(c[1], c.now)) {
    add_int(c.out, -2);
    return;
  }
  i64 at = c.db.expire_at(c[1]);
  if (at < 0) {
    add_int(c.out, -1);
    return;
  }
  i64 left = std::max<i64>(at - c.now, 0);
  add_int(c.out, in_ms ? left : (left + 500) / 1000);
}
void cmd_ttl(CmdCtx& c) { ttl_generic(c, false); }
void cmd_pttl(CmdCtx& c) { ttl_generic(c, true); }

void cmd_persist(CmdCtx& c) {
  if (!c.db.find(c[1], c.now)) {
    add_int(c.out, 0);
    return;
  }
  bool had = c.db.persist(c[1]);
  if (had) c.srv.dirty();
  add_int(c.out, had ? 1 : 0);
}

void cmd_type(CmdCtx& c) {
  Object* o = c.db.find_read(c[1], c.now);
  add_simple(c.out, o ? Object::type_name(o->type()) : "none");
}

void cmd_keys(CmdCtx& c) {
  const std::string_view pat = c[1];
  const bool all = pat == "*";
  std::vector<const std::string*> hits;
  c.db.keys.for_each([&](const std::string& k, Object&) {
    if (!all && !glob_match(pat, k)) return;
    i64 at = c.db.expire_at(k);
    if (at >= 0 && at <= c.now) return;  // expired, not yet reaped
    hits.push_back(&k);
  });
  add_array(c.out, hits.size());
  for (const std::string* k : hits) add_bulk(c.out, *k);
}

void cmd_scan(CmdCtx& c) {
  std::string_view cur_txt = c[1];
  u64 cursor = 0;
  {
    auto r = std::from_chars(cur_txt.data(), cur_txt.data() + cur_txt.size(), cursor);
    if (cur_txt.empty() || r.ec != std::errc() || r.ptr != cur_txt.data() + cur_txt.size()) {
      add_error(c.out, "ERR invalid cursor");
      return;
    }
  }
  std::string_view match;
  bool has_match = false;
  std::size_t count = 10;
  for (std::size_t i = 2; i < c.argc(); i += 2) {
    if (i + 1 >= c.argc()) {
      add_error(c.out, kErrSyntax);
      return;
    }
    if (ieq(c[i], "MATCH")) {
      match = c[i + 1];
      has_match = match != "*";
    } else if (ieq(c[i], "COUNT")) {
      auto n = parse_i64(c[i + 1]);
      if (!n) {
        add_error(c.out, kErrNotInt);
        return;
      }
      if (*n < 1) {
        add_error(c.out, kErrSyntax);
        return;
      }
      count = static_cast<std::size_t>(std::min<i64>(*n, 1000000));
    } else {
      add_error(c.out, kErrSyntax);
      return;
    }
  }

  std::vector<const std::string*> found;
  std::size_t budget = count * 10;  // bound the work when buckets are sparse
  do {
    cursor = c.db.keys.scan(cursor, [&](const std::string& k, Object&) { found.push_back(&k); });
  } while (cursor != 0 && found.size() < count && --budget > 0);

  std::vector<const std::string*> out;
  out.reserve(found.size());
  for (const std::string* k : found) {
    if (has_match && !glob_match(match, *k)) continue;
    i64 at = c.db.expire_at(*k);
    if (at >= 0 && at <= c.now) continue;
    out.push_back(k);
  }
  add_array(c.out, 2);
  add_bulk(c.out, std::to_string(cursor));
  add_array(c.out, out.size());
  for (const std::string* k : out) add_bulk(c.out, *k);
}

void cmd_dbsize(CmdCtx& c) { add_int(c.out, static_cast<i64>(c.db.size())); }

void cmd_flush(CmdCtx& c) {
  c.db.clear();
  c.srv.dirty();
  add_ok(c.out);
}

void cmd_rename(CmdCtx& c) {
  Object* o = c.db.find(c[1], c.now);
  if (!o) {
    add_error(c.out, "ERR no such key");
    return;
  }
  if (c[1] != c[2]) {
    const i64 at = c.db.expire_at(c[1]);
    Object moved = std::move(*o);
    c.db.remove(c[1]);
    c.db.set(c[2], std::move(moved));
    if (at >= 0) c.db.set_expire(c[2], at);
    c.srv.dirty();
  }
  add_ok(c.out);
}

}  // namespace

void register_key_commands(CommandTable& t) {
  t.add("del", -2, cmd_del);
  t.add("exists", -2, cmd_exists);
  t.add("expire", 3, cmd_expire);
  t.add("pexpire", 3, cmd_pexpire);
  t.add("ttl", 2, cmd_ttl);
  t.add("pttl", 2, cmd_pttl);
  t.add("persist", 2, cmd_persist);
  t.add("type", 2, cmd_type);
  t.add("keys", 2, cmd_keys);
  t.add("scan", -2, cmd_scan);
  t.add("dbsize", 1, cmd_dbsize);
  t.add("flushall", -1, cmd_flush);
  t.add("flushdb", -1, cmd_flush);
  t.add("rename", 3, cmd_rename);
}

}  // namespace mnemo
