// Db: the keyspace. One Dict maps key -> Object, a second maps key -> absolute
// expiry time (ms since epoch). Expiry is enforced two ways:
//   * lazily, whenever a key is looked up, and
//   * actively, by sampling random volatile keys from the cron (Redis-style).
#pragma once

#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

#include "dict.h"
#include "zset.h"

namespace mnemo {

using ListValue = std::deque<std::string>;
using HashValue = Dict<std::string>;

struct Object {
  enum class Type : u8 { String = 0, List = 1, Hash = 2, ZSet = 3 };

  std::variant<std::string, std::unique_ptr<ListValue>, std::unique_ptr<HashValue>, std::unique_ptr<ZSet>> v;

  Type type() const { return static_cast<Type>(v.index()); }

  std::string& str() { return std::get<0>(v); }
  ListValue& list() { return *std::get<1>(v); }
  HashValue& hash() { return *std::get<2>(v); }
  ZSet& zset() { return *std::get<3>(v); }

  static Object make_string(std::string_view s) {
    Object o;
    o.v.emplace<0>(s);
    return o;
  }
  static Object make_list() {
    Object o;
    o.v.emplace<1>(std::make_unique<ListValue>());
    return o;
  }
  static Object make_hash() {
    Object o;
    o.v.emplace<2>(std::make_unique<HashValue>());
    return o;
  }
  static Object make_zset() {
    Object o;
    o.v.emplace<3>(std::make_unique<ZSet>());
    return o;
  }

  static const char* type_name(Type t) {
    switch (t) {
      case Type::String: return "string";
      case Type::List: return "list";
      case Type::Hash: return "hash";
      case Type::ZSet: return "zset";
    }
    return "none";
  }
};

class Db {
 public:
  Dict<Object> keys;
  Dict<i64> expires;  // key -> absolute unix time in ms
  u64 expired_total = 0;
  u64 hits = 0;
  u64 misses = 0;

  // Looks a key up, enforcing expiry. nullptr if absent or expired.
  Object* find(std::string_view key, i64 now);
  // Same, but feeds the keyspace hit/miss counters (used by read commands).
  Object* find_read(std::string_view key, i64 now);

  // Inserts or overwrites. A fresh TTL is not set; an existing one is cleared
  // unless `keep_ttl`. Returns the stored object.
  Object* set(std::string_view key, Object&& obj, bool keep_ttl = false);

  bool remove(std::string_view key);
  void set_expire(std::string_view key, i64 at_ms);
  bool persist(std::string_view key);
  // Absolute expiry in ms, or -1 when the key has no TTL.
  i64 expire_at(std::string_view key);

  // Samples volatile keys and deletes expired ones; stops when the sample is
  // mostly live or the time budget is spent. Returns keys deleted.
  std::size_t active_expire(i64 now, i64 budget_us);

  void clear();
  std::size_t size() const { return keys.size(); }
};

}  // namespace mnemo
