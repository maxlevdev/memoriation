#include "db.h"

#include <algorithm>

namespace mnemo {

Object* Db::find(std::string_view key, i64 now) {
  Object* o = keys.find(key);
  if (!o) return nullptr;
  if (!expires.empty()) {
    if (i64* e = expires.find(key); e && *e <= now) {
      expires.erase(key);
      keys.erase(key);
      ++expired_total;
      return nullptr;
    }
  }
  return o;
}

Object* Db::find_read(std::string_view key, i64 now) {
  Object* o = find(key, now);
  if (o)
    ++hits;
  else
    ++misses;
  return o;
}

Object* Db::set(std::string_view key, Object&& obj, bool keep_ttl) {
  auto [slot, inserted] = keys.try_emplace(key, std::move(obj));
  if (!inserted) {
    *slot = std::move(obj);
    if (!keep_ttl && !expires.empty()) expires.erase(key);
  }
  return slot;
}

bool Db::remove(std::string_view key) {
  if (!expires.empty()) expires.erase(key);
  return keys.erase(key);
}

void Db::set_expire(std::string_view key, i64 at_ms) {
  auto [slot, inserted] = expires.try_emplace(key, i64{at_ms});
  if (!inserted) *slot = at_ms;
}

bool Db::persist(std::string_view key) {
  if (expires.empty()) return false;
  return expires.erase(key);
}

i64 Db::expire_at(std::string_view key) {
  if (expires.empty()) return -1;
  i64* e = expires.find(key);
  return e ? *e : -1;
}

std::size_t Db::active_expire(i64 now, i64 budget_us) {
  std::size_t total = 0;
  const i64 start = mono_us();
  for (;;) {
    std::size_t sampled = 0, expired = 0;
    const std::size_t n = std::min<std::size_t>(20, expires.size());
    for (std::size_t i = 0; i < n; ++i) {
      auto* node = expires.random_node();
      if (!node) break;
      ++sampled;
      if (node->val <= now) {
        std::string k = node->key;  // copy: erase() frees the node
        remove(k);
        ++expired;
        ++expired_total;
      }
    }
    total += expired;
    if (sampled == 0 || expired * 4 <= sampled) break;  // <= 25% stale: good enough
    if (mono_us() - start >= budget_us) break;
  }
  return total;
}

void Db::clear() {
  keys.clear();
  expires.clear();
}

}  // namespace mnemo
