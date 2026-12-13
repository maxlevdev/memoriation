#include <cmath>

#include "command.h"

namespace mnemo {

namespace {

Object* get_zset(CmdCtx& c, bool create, bool* missing) {
  *missing = false;
  Object* o = c.db.find(c[1], c.now);
  if (!o) {
    if (!create) {
      *missing = true;
      return nullptr;
    }
    return c.db.set(c[1], Object::make_zset());
  }
  if (o->type() != Object::Type::ZSet) {
    add_error(c.out, kErrWrongType);
    return nullptr;
  }
  return o;
}

void drop_if_empty(CmdCtx& c, Object* o) {
  if (o->zset().size() == 0) c.db.remove(c[1]);
}

inline void add_score(std::string& out, double d) { add_bulk(out, format_double(d)); }

// "1.5", "(1.5" (exclusive), "-inf", "+inf"
bool parse_bound(std::string_view s, double* v, bool* exclusive) {
  *exclusive = false;
  if (!s.empty() && s[0] == '(') {
    *exclusive = true;
    s.remove_prefix(1);
  }
  auto d = parse_double(s);
  if (!d) return false;
  *v = *d;
  return true;
}

void cmd_zadd(CmdCtx& c) {
  bool nx = false, xx = false, ch = false;
  std::size_t i = 2;
  for (; i < c.argc(); ++i) {
    if (ieq(c[i], "NX"))
      nx = true;
    else if (ieq(c[i], "XX"))
      xx = true;
    else if (ieq(c[i], "CH"))
      ch = true;
    else
      break;
  }
  if (nx && xx) {
    add_error(c.out, "ERR XX and NX options at the same time are not compatible");
    return;
  }
  const std::size_t rest = c.argc() - i;
  if (rest == 0 || rest % 2 != 0) {
    add_error(c.out, kErrSyntax);
    return;
  }
  std::vector<double> scores;
  scores.reserve(rest / 2);
  for (std::size_t j = i; j < c.argc(); j += 2) {
    auto s = parse_double(c[j]);
    if (!s) {
      add_error(c.out, kErrNotFloat);
      return;
    }
    scores.push_back(*s);
  }
  bool missing = false;
  if (xx) {  // XX never creates the key
    Object* o = get_zset(c, false, &missing);
    if (!o) {
      if (missing) add_int(c.out, 0);
      return;
    }
  }
  Object* o = get_zset(c, true, &missing);
  if (!o) return;
  ZSet& z = o->zset();
  i64 added = 0, changed = 0;
  std::size_t k = 0;
  for (std::size_t j = i; j < c.argc(); j += 2, ++k) {
    double cur;
    const bool exists = z.score_of(c[j + 1], &cur);
    if ((nx && exists) || (xx && !exists)) continue;
    switch (z.add(c[j + 1], scores[k])) {
      case ZSet::AddResult::Added: ++added; break;
      case ZSet::AddResult::Updated: ++changed; break;
      case ZSet::AddResult::Unchanged: break;
    }
  }
  if (added + changed > 0) c.srv.dirty(static_cast<u64>(added + changed));
  drop_if_empty(c, o);
  add_int(c.out, ch ? added + changed : added);
}

void cmd_zscore(CmdCtx& c) {
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_null(c.out);
    return;
  }
  double s;
  if (o->zset().score_of(c[2], &s))
    add_score(c.out, s);
  else
    add_null(c.out);
}

void rank_generic(CmdCtx& c, bool reverse) {
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_null(c.out);
    return;
  }
  i64 r = o->zset().rank(c[2]);
  if (r < 0) {
    add_null(c.out);
    return;
  }
  add_int(c.out, reverse ? static_cast<i64>(o->zset().size()) - 1 - r : r);
}
void cmd_zrank(CmdCtx& c) { rank_generic(c, false); }
void cmd_zrevrank(CmdCtx& c) { rank_generic(c, true); }

void cmd_zcard(CmdCtx& c) {
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  add_int(c.out, static_cast<i64>(o->zset().size()));
}

void cmd_zrem(CmdCtx& c) {
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  i64 n = 0;
  for (std::size_t i = 2; i < c.argc(); ++i)
    if (o->zset().remove(c[i])) ++n;
  if (n > 0) c.srv.dirty(static_cast<u64>(n));
  drop_if_empty(c, o);
  add_int(c.out, n);
}

void cmd_zincrby(CmdCtx& c) {
  auto inc = parse_double(c[2]);
  if (!inc) {
    add_error(c.out, kErrNotFloat);
    return;
  }
  bool missing = false;
  Object* o = get_zset(c, true, &missing);
  if (!o) return;
  ZSet& z = o->zset();
  double cur = 0;
  z.score_of(c[3], &cur);
  double next = cur + *inc;
  if (std::isnan(next)) {
    add_error(c.out, "ERR resulting score is not a number (NaN)");
    drop_if_empty(c, o);
    return;
  }
  z.add(c[3], next);
  c.srv.dirty();
  add_score(c.out, next);
}

void range_generic(CmdCtx& c, bool reverse) {
  auto s = parse_i64(c[2]);
  auto e = parse_i64(c[3]);
  if (!s || !e) {
    add_error(c.out, kErrNotInt);
    return;
  }
  bool withscores = false;
  if (c.argc() == 5 && ieq(c[4], "WITHSCORES"))
    withscores = true;
  else if (c.argc() != 4) {
    add_error(c.out, kErrSyntax);
    return;
  }
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_array(c.out, 0);
    return;
  }
  ZSet& z = o->zset();
  const i64 len = static_cast<i64>(z.size());
  i64 start = *s, stop = *e;
  if (start < 0) start += len;
  if (stop < 0) stop += len;
  if (start < 0) start = 0;
  if (start >= len || start > stop) {
    add_array(c.out, 0);
    return;
  }
  if (stop >= len) stop = len - 1;
  const std::size_t n = static_cast<std::size_t>(stop - start + 1);
  add_array(c.out, withscores ? n * 2 : n);
  ZSet::Node* x = z.at(static_cast<std::size_t>(reverse ? len - 1 - start : start));
  for (std::size_t i = 0; i < n && x; ++i) {
    add_bulk(c.out, x->member);
    if (withscores) add_score(c.out, x->score);
    x = reverse ? x->backward : x->level[0].forward;
  }
}
void cmd_zrange(CmdCtx& c) { range_generic(c, false); }
void cmd_zrevrange(CmdCtx& c) { range_generic(c, true); }

// Calls fn(node) for every node with min <= score <= max in ascending order,
// stopping early when fn returns false.
template <class F>
void walk_score_range(ZSet& z, double min, bool minex, double max, bool maxex, F&& fn) {
  for (ZSet::Node* x = z.first_at_least(min, minex); x; x = x->level[0].forward) {
    if (maxex ? x->score >= max : x->score > max) break;
    if (!fn(x)) break;
  }
}

void cmd_zrangebyscore(CmdCtx& c) {
  double min, max;
  bool minex, maxex;
  if (!parse_bound(c[2], &min, &minex) || !parse_bound(c[3], &max, &maxex)) {
    add_error(c.out, "ERR min or max is not a float");
    return;
  }
  bool withscores = false;
  i64 offset = 0, limit = -1;
  for (std::size_t i = 4; i < c.argc(); ++i) {
    if (ieq(c[i], "WITHSCORES")) {
      withscores = true;
    } else if (ieq(c[i], "LIMIT") && i + 2 < c.argc()) {
      auto o = parse_i64(c[i + 1]);
      auto l = parse_i64(c[i + 2]);
      if (!o || !l) {
        add_error(c.out, kErrNotInt);
        return;
      }
      offset = *o;
      limit = *l;
      i += 2;
    } else {
      add_error(c.out, kErrSyntax);
      return;
    }
  }
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_array(c.out, 0);
    return;
  }
  std::vector<const ZSet::Node*> hits;
  i64 skipped = 0;
  walk_score_range(o->zset(), min, minex, max, maxex, [&](ZSet::Node* x) {
    if (skipped < offset) {
      ++skipped;
      return true;
    }
    if (limit >= 0 && static_cast<i64>(hits.size()) >= limit) return false;
    hits.push_back(x);
    return true;
  });
  add_array(c.out, withscores ? hits.size() * 2 : hits.size());
  for (const ZSet::Node* x : hits) {
    add_bulk(c.out, x->member);
    if (withscores) add_score(c.out, x->score);
  }
}

void cmd_zcount(CmdCtx& c) {
  double min, max;
  bool minex, maxex;
  if (!parse_bound(c[2], &min, &minex) || !parse_bound(c[3], &max, &maxex)) {
    add_error(c.out, "ERR min or max is not a float");
    return;
  }
  bool missing = false;
  Object* o = get_zset(c, false, &missing);
  if (!o) {
    if (missing) add_int(c.out, 0);
    return;
  }
  i64 n = 0;
  walk_score_range(o->zset(), min, minex, max, maxex, [&](ZSet::Node*) {
    ++n;
    return true;
  });
  add_int(c.out, n);
}

}  // namespace

void register_zset_commands(CommandTable& t) {
  t.add("zadd", -4, cmd_zadd);
  t.add("zscore", 3, cmd_zscore);
  t.add("zrank", 3, cmd_zrank);
  t.add("zrevrank", 3, cmd_zrevrank);
  t.add("zcard", 2, cmd_zcard);
  t.add("zrem", -3, cmd_zrem);
  t.add("zincrby", 4, cmd_zincrby);
  t.add("zrange", -4, cmd_zrange);
  t.add("zrevrange", -4, cmd_zrevrange);
  t.add("zrangebyscore", -4, cmd_zrangebyscore);
  t.add("zcount", 4, cmd_zcount);
}

}  // namespace mnemo
