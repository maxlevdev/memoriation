// Dict<V>: string-keyed hash table with *incremental* rehashing.
//
// Growing or shrinking never stops the world. A second table is allocated and
// every operation migrates a small number of buckets from the old table to the
// new one, so worst-case latency stays flat even with millions of keys.
// While a rehash is in flight, lookups consult both tables and inserts go to
// the new one.
//
// Nodes are heap-allocated and never move, so `V*` pointers returned by
// find()/try_emplace() stay valid until that key is erased or the Dict dies.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../util.h"

namespace mnemo {

inline u64 bit_reverse64(u64 v) {
  v = ((v >> 1) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1);
  v = ((v >> 2) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2);
  v = ((v >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((v & 0x0F0F0F0F0F0F0F0FULL) << 4);
  return __builtin_bswap64(v);
}

template <class V>
class Dict {
 public:
  struct Node {
    Node* next;
    u64 hash;
    std::string key;
    V val;
    Node(u64 h, std::string_view k, V&& v) : next(nullptr), hash(h), key(k), val(std::move(v)) {}
  };

  Dict() = default;
  Dict(const Dict&) = delete;
  Dict& operator=(const Dict&) = delete;
  Dict(Dict&& o) noexcept { steal(o); }
  Dict& operator=(Dict&& o) noexcept {
    if (this != &o) {
      clear();
      steal(o);
    }
    return *this;
  }
  ~Dict() { clear(); }

  std::size_t size() const { return t_[0].used + t_[1].used; }
  bool empty() const { return size() == 0; }
  bool rehashing() const { return rehashing_; }
  std::size_t bucket_count() const { return t_[0].b.size() + t_[1].b.size(); }

  V* find(std::string_view key) {
    Node* n = find_node(key, hash_bytes(key));
    return n ? &n->val : nullptr;
  }

  // Inserts key -> val if the key is absent. `val` is only moved-from when the
  // insert actually happens, so callers may reuse it after a `false` result.
  std::pair<V*, bool> try_emplace(std::string_view key, V&& val) {
    u64 h = hash_bytes(key);
    if (Node* n = find_node(key, h)) return {&n->val, false};
    expand_if_needed();
    Table& tb = rehashing_ ? t_[1] : t_[0];
    std::size_t idx = h & (tb.b.size() - 1);
    Node* n = new Node(h, key, std::move(val));
    n->next = tb.b[idx];
    tb.b[idx] = n;
    ++tb.used;
    return {&n->val, true};
  }

  bool erase(std::string_view key) {
    if (empty()) return false;
    u64 h = hash_bytes(key);
    if (rehashing_) rehash_step(1);
    for (int t = 0; t < 2; ++t) {
      Table& tb = t_[t];
      if (tb.b.empty()) {
        if (!rehashing_) break;
        continue;
      }
      Node** pp = &tb.b[h & (tb.b.size() - 1)];
      while (*pp) {
        Node* n = *pp;
        if (n->hash == h && n->key == key) {
          *pp = n->next;
          delete n;
          --tb.used;
          shrink_if_needed();
          return true;
        }
        pp = &n->next;
      }
      if (!rehashing_) break;
    }
    return false;
  }

  void clear() {
    for (auto& tb : t_) {
      for (Node*& head : tb.b) {
        for (Node* n = head; n;) {
          Node* next = n->next;
          delete n;
          n = next;
        }
        head = nullptr;
      }
      tb.b.clear();
      tb.b.shrink_to_fit();
      tb.used = 0;
    }
    rehashing_ = false;
    rehash_idx_ = 0;
  }

  // Visits every entry. The callback must not insert or erase.
  template <class F>
  void for_each(F&& fn) {
    for (auto& tb : t_)
      for (Node* e : tb.b)
        for (; e; e = e->next) fn(static_cast<const std::string&>(e->key), e->val);
  }

  // Uniform-ish random entry (nullptr if empty). Used for expiry sampling.
  Node* random_node() {
    if (empty()) return nullptr;
    if (rehashing_) rehash_step(1);
    Node* he = nullptr;
    if (rehashing_) {
      const std::size_t s0 = t_[0].b.size(), s1 = t_[1].b.size();
      do {
        std::size_t h = rehash_idx_ + rand_u64() % (s0 + s1 - rehash_idx_);
        he = h >= s0 ? t_[1].b[h - s0] : t_[0].b[h];
      } while (he == nullptr);
    } else {
      const std::size_t m = t_[0].b.size() - 1;
      do {
        he = t_[0].b[rand_u64() & m];
      } while (he == nullptr);
    }
    std::size_t len = 0;
    for (Node* e = he; e; e = e->next) ++len;
    std::size_t pick = rand_u64() % len;
    while (pick--) he = he->next;
    return he;
  }

  // Stateless cursor iteration (reverse-binary increment, as in Redis SCAN).
  // Guarantees every key present for the whole scan is visited at least once,
  // even if the table grows or shrinks in between. Returns the next cursor;
  // 0 means the scan is complete.
  template <class F>
  u64 scan(u64 cursor, F&& fn) {
    if (empty()) return 0;
    auto visit = [&](Node* e) {
      while (e) {
        Node* next = e->next;
        fn(static_cast<const std::string&>(e->key), e->val);
        e = next;
      }
    };
    u64 v = cursor;
    if (!rehashing_) {
      const u64 m0 = t_[0].b.size() - 1;
      visit(t_[0].b[v & m0]);
      v |= ~m0;
      v = bit_reverse64(bit_reverse64(v) + 1);
    } else {
      const Table* small = &t_[0];
      const Table* big = &t_[1];
      if (small->b.size() > big->b.size()) std::swap(small, big);
      const u64 m0 = small->b.size() - 1, m1 = big->b.size() - 1;
      visit(small->b[v & m0]);
      do {
        visit(big->b[v & m1]);
        v |= ~m1;
        v = bit_reverse64(bit_reverse64(v) + 1);
      } while (v & (m0 ^ m1));
    }
    return v;
  }

  // Migrates up to `n` buckets. Returns true while more work remains.
  bool rehash_step(std::size_t n) {
    if (!rehashing_) return false;
    std::size_t empty_visits = n * 10;
    while (n-- && t_[0].used != 0) {
      while (t_[0].b[rehash_idx_] == nullptr) {
        ++rehash_idx_;
        if (--empty_visits == 0) return true;
      }
      Node* e = t_[0].b[rehash_idx_];
      while (e) {
        Node* next = e->next;
        std::size_t i = e->hash & (t_[1].b.size() - 1);
        e->next = t_[1].b[i];
        t_[1].b[i] = e;
        --t_[0].used;
        ++t_[1].used;
        e = next;
      }
      t_[0].b[rehash_idx_] = nullptr;
      ++rehash_idx_;
    }
    if (t_[0].used == 0) {
      t_[0].b = std::move(t_[1].b);
      t_[0].used = t_[1].used;
      t_[1].b = {};
      t_[1].used = 0;
      rehashing_ = false;
      rehash_idx_ = 0;
      return false;
    }
    return true;
  }

  // Time-boxed rehash used by the server cron. Returns buckets-steps done.
  std::size_t rehash_for_us(i64 budget_us) {
    if (!rehashing_) return 0;
    i64 start = mono_us();
    std::size_t steps = 0;
    while (rehash_step(100)) {
      steps += 100;
      if (mono_us() - start >= budget_us) break;
    }
    return steps;
  }

 private:
  struct Table {
    std::vector<Node*> b;
    std::size_t used = 0;
  };

  void steal(Dict& o) {
    t_[0] = std::move(o.t_[0]);
    t_[1] = std::move(o.t_[1]);
    rehashing_ = o.rehashing_;
    rehash_idx_ = o.rehash_idx_;
    for (auto& tb : o.t_) {
      tb.b = {};
      tb.used = 0;
    }
    o.rehashing_ = false;
    o.rehash_idx_ = 0;
  }

  Node* find_node(std::string_view key, u64 h) {
    if (empty()) return nullptr;
    if (rehashing_) rehash_step(1);
    for (int t = 0; t < 2; ++t) {
      Table& tb = t_[t];
      if (tb.b.empty()) {
        if (!rehashing_) break;
        continue;
      }
      for (Node* n = tb.b[h & (tb.b.size() - 1)]; n; n = n->next)
        if (n->hash == h && n->key == key) return n;
      if (!rehashing_) break;
    }
    return nullptr;
  }

  void start_rehash(std::size_t new_size) {
    t_[1].b.assign(new_size, nullptr);
    t_[1].used = 0;
    rehashing_ = true;
    rehash_idx_ = 0;
  }

  void expand_if_needed() {
    if (rehashing_) return;
    if (t_[0].b.empty()) {
      t_[0].b.assign(4, nullptr);
      return;
    }
    if (t_[0].used >= t_[0].b.size()) start_rehash(next_pow2(t_[0].used + 1));
  }

  void shrink_if_needed() {
    if (rehashing_) return;
    std::size_t sz = t_[0].b.size();
    if (sz > 16 && t_[0].used * 8 < sz)
      start_rehash(static_cast<std::size_t>(next_pow2(t_[0].used * 2 < 16 ? 16 : t_[0].used * 2)));
  }

  Table t_[2];
  bool rehashing_ = false;
  std::size_t rehash_idx_ = 0;
};

}  // namespace mnemo
