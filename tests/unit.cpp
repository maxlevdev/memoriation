// Unit tests for the data structures and the wire protocol. No framework:
// CHECK() records a failure and keeps going, main() returns non-zero if any
// check failed. Built together with the real library objects.
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "net/buffer.h"
#include "persist/snapshot.h"
#include "proto/resp.h"
#include "store/db.h"
#include "store/dict.h"
#include "store/zset.h"
#include "util.h"

using namespace mnemo;

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(cond)) {                                                             \
      ++g_failed;                                                              \
      std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
    }                                                                          \
  } while (0)

static void run(const char* name, void (*fn)()) {
  int before = g_failed;
  fn();
  std::printf("[%s] %s\n", g_failed == before ? " ok " : "FAIL", name);
}

// ---------------------------------------------------------------------------
static void test_numbers() {
  CHECK(parse_i64("0") == 0);
  CHECK(parse_i64("-1") == -1);
  CHECK(parse_i64("9223372036854775807") == INT64_MAX);
  CHECK(parse_i64("-9223372036854775808") == INT64_MIN);
  CHECK(!parse_i64("9223372036854775808"));
  CHECK(!parse_i64(""));
  CHECK(!parse_i64("-"));
  CHECK(!parse_i64("+1"));
  CHECK(!parse_i64("007"));
  CHECK(!parse_i64("-0"));
  CHECK(!parse_i64(" 1"));
  CHECK(!parse_i64("1 "));
  CHECK(!parse_i64("1.5"));
  CHECK(!parse_i64("12abc"));

  CHECK(parse_double("1.5") == 1.5);
  CHECK(parse_double("-inf") && std::isinf(*parse_double("-inf")));
  CHECK(parse_double("+inf") && *parse_double("+inf") > 0);
  CHECK(parse_double("1e3") == 1000.0);
  CHECK(!parse_double("nan"));
  CHECK(!parse_double(""));
  CHECK(!parse_double(" 1"));
  CHECK(!parse_double("1x"));
  CHECK(!parse_double("1e999"));

  CHECK(format_double(1.0) == "1");
  CHECK(format_double(-3.0) == "-3");
  CHECK(format_double(1.5) == "1.5");
  CHECK(format_double(INFINITY) == "inf");
  CHECK(format_double(-INFINITY) == "-inf");
  CHECK(parse_double(format_double(0.1)) == 0.1);  // round-trips exactly

  CHECK(next_pow2(0) == 1);
  CHECK(next_pow2(1) == 1);
  CHECK(next_pow2(5) == 8);
  CHECK(next_pow2(64) == 64);
  CHECK(next_pow2(65) == 128);
}

static void test_glob() {
  CHECK(glob_match("*", ""));
  CHECK(glob_match("*", "anything"));
  CHECK(glob_match("h?llo", "hello"));
  CHECK(!glob_match("h?llo", "hllo"));
  CHECK(glob_match("h*llo", "heeeello"));
  CHECK(glob_match("h*llo", "hllo"));
  CHECK(glob_match("h[ae]llo", "hallo"));
  CHECK(!glob_match("h[ae]llo", "hillo"));
  CHECK(glob_match("h[^e]llo", "hallo"));
  CHECK(!glob_match("h[^e]llo", "hello"));
  CHECK(glob_match("h[a-c]llo", "hbllo"));
  CHECK(!glob_match("h[a-c]llo", "hdllo"));
  CHECK(glob_match("a\\*b", "a*b"));
  CHECK(!glob_match("a\\*b", "axb"));
  CHECK(glob_match("*a*b*c*", "xxaxxbxxcxx"));
  CHECK(!glob_match("*a*b*c*", "xxcxxbxxaxx"));
  CHECK(glob_match("[", "["));  // unterminated class is literal
  CHECK(!glob_match("abc", "abcd"));
  CHECK(!glob_match("abcd", "abc"));
  // pathological pattern must stay fast (no exponential backtracking)
  CHECK(!glob_match("*a*a*a*a*a*a*a*a*a*a*b", std::string(200, 'a')));
  CHECK(ieq("get", "GET") && ieq("GeT", "GET") && !ieq("gets", "GET") && !ieq("ge", "GET"));
}

// ---------------------------------------------------------------------------
static void test_dict_matches_model() {
  std::mt19937_64 rng(42);
  Dict<int> d;
  std::unordered_map<std::string, int> model;
  bool saw_rehash = false;
  for (int step = 0; step < 60000; ++step) {
    std::string k = "key" + std::to_string(rng() % 6000);
    int op = static_cast<int>(rng() % 10);
    if (op < 5) {
      int v = static_cast<int>(rng() % 1000000);
      auto [slot, inserted] = d.try_emplace(k, int{v});
      auto [it, minserted] = model.try_emplace(k, v);
      CHECK(inserted == minserted);
      CHECK(*slot == it->second);
    } else if (op < 8) {
      CHECK(d.erase(k) == (model.erase(k) == 1));
    } else {
      int* p = d.find(k);
      auto it = model.find(k);
      CHECK((p != nullptr) == (it != model.end()));
      if (p && it != model.end()) CHECK(*p == it->second);
    }
    if (d.rehashing()) saw_rehash = true;
    if (step % 5000 == 0) CHECK(d.size() == model.size());
  }
  CHECK(saw_rehash);
  CHECK(d.size() == model.size());
  std::size_t visited = 0;
  d.for_each([&](const std::string& k, int& v) {
    auto it = model.find(k);
    CHECK(it != model.end() && it->second == v);
    ++visited;
  });
  CHECK(visited == model.size());
  // drain it: shrinking must not lose or duplicate anything
  for (auto it = model.begin(); it != model.end();) {
    CHECK(d.erase(it->first));
    it = model.erase(it);
  }
  CHECK(d.empty());
  CHECK(!d.find("key1"));
}

static void test_dict_random_node_and_rehash_budget() {
  Dict<int> d;
  CHECK(d.random_node() == nullptr);
  for (int i = 0; i < 20000; ++i) {
    int v = i;
    d.try_emplace("k" + std::to_string(i), std::move(v));
  }
  for (int i = 0; i < 2000; ++i) {
    auto* n = d.random_node();
    CHECK(n != nullptr);
    if (n) CHECK(d.find(n->key) != nullptr);
  }
  d.rehash_for_us(1000000);
  CHECK(!d.rehashing());
  CHECK(d.size() == 20000);
}

static void test_dict_scan() {
  // Every key that exists for the whole scan must be visited even while the
  // table grows (a burst of inserts) and shrinks (the burst is erased again)
  // between scan calls. The churn stops after 100 rounds so the scan can finish.
  Dict<int> d;
  std::set<std::string> stable;
  for (int i = 0; i < 2000; ++i) {
    int v = i;
    std::string k = "stable" + std::to_string(i);
    d.try_emplace(k, std::move(v));
    stable.insert(k);
  }
  std::set<std::string> seen;
  u64 cursor = 0;
  int rounds = 0;
  bool grew = false, shrank = false;
  std::size_t peak = 0;
  do {
    cursor = d.scan(cursor, [&](const std::string& k, int&) { seen.insert(k); });
    ++rounds;
    if (rounds <= 50) {  // grow: +400 keys per round
      for (int j = 0; j < 400; ++j) {
        int v = 0;
        d.try_emplace("churn" + std::to_string((rounds - 1) * 400 + j), std::move(v));
      }
      peak = std::max(peak, d.bucket_count());
      grew = grew || d.rehashing();
    } else if (rounds <= 100) {  // shrink: erase them all again
      for (int j = 0; j < 400; ++j) d.erase("churn" + std::to_string((rounds - 51) * 400 + j));
      shrank = shrank || d.rehashing();
    }
  } while (cursor != 0 && rounds < 200000);
  CHECK(cursor == 0);
  CHECK(grew && shrank);
  CHECK(d.size() == stable.size());
  for (const auto& k : stable) CHECK(seen.count(k) == 1);
  CHECK(rounds > 100);

  Dict<int> empty;
  CHECK(empty.scan(0, [](const std::string&, int&) {}) == 0);
}

static void test_dict_move() {
  Dict<std::string> a;
  for (int i = 0; i < 100; ++i) a.try_emplace("k" + std::to_string(i), std::string("v"));
  Dict<std::string> b(std::move(a));
  CHECK(a.size() == 0 && b.size() == 100);
  CHECK(b.find("k42") && *b.find("k42") == "v");
  Dict<std::string> c;
  c = std::move(b);
  CHECK(c.size() == 100 && b.size() == 0);
}

// ---------------------------------------------------------------------------
static void test_zset_matches_model() {
  std::mt19937_64 rng(7);
  ZSet z;
  std::map<std::string, double> by_member;
  std::set<std::pair<double, std::string>> ordered;
  for (int step = 0; step < 30000; ++step) {
    std::string m = "m" + std::to_string(rng() % 500);
    int op = static_cast<int>(rng() % 10);
    if (op < 6) {
      double score = static_cast<double>(static_cast<int>(rng() % 100) - 50) / 2.0;
      auto it = by_member.find(m);
      ZSet::AddResult r = z.add(m, score);
      if (it == by_member.end()) {
        CHECK(r == ZSet::AddResult::Added);
      } else if (it->second == score) {
        CHECK(r == ZSet::AddResult::Unchanged);
      } else {
        CHECK(r == ZSet::AddResult::Updated);
        ordered.erase({it->second, m});
      }
      if (it == by_member.end() || it->second != score) ordered.insert({score, m});
      by_member[m] = score;
    } else {
      bool had = by_member.count(m) == 1;
      CHECK(z.remove(m) == had);
      if (had) {
        ordered.erase({by_member[m], m});
        by_member.erase(m);
      }
    }
    CHECK(z.size() == by_member.size());
  }
  // full ordering, ranks, random access and back-links must all agree
  std::size_t idx = 0;
  const ZSet::Node* prev = nullptr;
  for (const auto& [score, member] : ordered) {
    ZSet::Node* n = z.at(idx);
    CHECK(n != nullptr);
    if (!n) break;
    CHECK(n->member == member && n->score == score);
    CHECK(n->backward == prev);
    CHECK(z.rank(member) == static_cast<i64>(idx));
    double s = 0;
    CHECK(z.score_of(member, &s) && s == score);
    prev = n;
    ++idx;
  }
  CHECK(z.at(idx) == nullptr);
  CHECK(z.rank("nope") == -1);
  if (!ordered.empty()) {
    CHECK(z.first()->member == ordered.begin()->second);
    CHECK(z.last()->member == ordered.rbegin()->second);
  }
  // first_at_least against lower_bound
  for (double probe = -30; probe <= 30; probe += 0.5) {
    for (bool excl : {false, true}) {
      ZSet::Node* n = z.first_at_least(probe, excl);
      auto it = std::find_if(ordered.begin(), ordered.end(),
                             [&](const auto& e) { return excl ? e.first > probe : e.first >= probe; });
      if (it == ordered.end())
        CHECK(n == nullptr);
      else
        CHECK(n && n->score == it->first && n->member == it->second);
    }
  }
}

// ---------------------------------------------------------------------------
static std::string enc(std::initializer_list<std::string> parts) {
  std::string out = "*" + std::to_string(parts.size()) + "\r\n";
  for (const auto& p : parts) out += "$" + std::to_string(p.size()) + "\r\n" + p + "\r\n";
  return out;
}

static void test_resp_parser() {
  std::vector<std::string_view> args;
  ParseOut po;

  const std::string full = enc({"SET", "key", std::string("va\r\nl\0ue", 8)});
  CHECK(parse_request(full.data(), full.size(), args, po) == ParseStatus::Ok);
  CHECK(po.consumed == full.size() && args.size() == 3);
  CHECK(args[0] == "SET" && args[1] == "key" && args[2] == std::string_view("va\r\nl\0ue", 8));

  // every strict prefix must be NeedMore (never Ok, never Error) with a sane hint
  for (std::size_t n = 0; n < full.size(); ++n) {
    ParseStatus st = parse_request(full.data(), n, args, po);
    CHECK(st == ParseStatus::NeedMore);
    CHECK(po.need > n);
  }
  // two pipelined requests: consumed marks the boundary
  const std::string two = enc({"GET", "a"}) + enc({"GET", "b"});
  CHECK(parse_request(two.data(), two.size(), args, po) == ParseStatus::Ok);
  CHECK(po.consumed == enc({"GET", "a"}).size() && args.size() == 2 && args[1] == "a");

  // empty bulk and empty commands
  const std::string e = enc({"SET", "", ""});
  CHECK(parse_request(e.data(), e.size(), args, po) == ParseStatus::Ok && args.size() == 3 &&
        args[1].empty());
  CHECK(parse_request("*0\r\n", 4, args, po) == ParseStatus::Ok && args.empty() && po.consumed == 4);
  CHECK(parse_request("*-1\r\n", 5, args, po) == ParseStatus::Ok && args.empty());

  // inline
  CHECK(parse_request("PING\r\n", 6, args, po) == ParseStatus::Ok && args.size() == 1);
  CHECK(parse_request("SET  a\tb \n", 10, args, po) == ParseStatus::Ok && args.size() == 3 &&
        args[2] == "b" && po.consumed == 10);
  CHECK(parse_request("\r\n", 2, args, po) == ParseStatus::Ok && args.empty());
  CHECK(parse_request("PIN", 3, args, po) == ParseStatus::NeedMore);

  // malformed input
  auto bad = [&](const std::string& s) {
    return parse_request(s.data(), s.size(), args, po) == ParseStatus::Error && po.error != nullptr;
  };
  CHECK(bad("*abc\r\n"));
  CHECK(bad("*1\r\nfoo\r\n"));
  CHECK(bad("*1\r\n$abc\r\n"));
  CHECK(bad("*1\r\n$-5\r\n"));
  CHECK(bad("*1\r\n$3\r\nabcXY"));
  CHECK(bad("*2000000\r\n"));
  CHECK(bad("*1\r\n$600000000\r\n"));
  CHECK(bad("*" + std::string(40, '1')));  // header line never terminates
  CHECK(bad(std::string(kMaxInlineLen + 10, 'x')));  // runaway inline line
}

static void test_resp_encoding() {
  std::string o;
  add_ok(o);
  add_simple(o, "PONG");
  add_error(o, "ERR boom");
  add_int(o, -42);
  add_bulk(o, "hi");
  add_null(o);
  add_array(o, 2);
  add_null_array(o);
  CHECK(o == "+OK\r\n+PONG\r\n-ERR boom\r\n:-42\r\n$2\r\nhi\r\n$-1\r\n*2\r\n*-1\r\n");
}

// ---------------------------------------------------------------------------
static void test_bytebuf() {
  ByteBuf b;
  CHECK(b.readable() == 0);
  char* p = b.prepare(10);
  std::memcpy(p, "0123456789", 10);
  b.commit(10);
  CHECK(b.readable() == 10 && std::memcmp(b.rdata(), "0123456789", 10) == 0);
  b.consume(4);
  CHECK(b.readable() == 6 && b.rdata()[0] == '4');
  // growing preserves unread bytes (compaction + realloc path)
  std::string big(100000, 'z');
  p = b.prepare(big.size());
  std::memcpy(p, big.data(), big.size());
  b.commit(big.size());
  CHECK(b.readable() == 6 + big.size());
  CHECK(std::memcmp(b.rdata(), "456789", 6) == 0);
  CHECK(b.rdata()[6] == 'z' && b.rdata()[b.readable() - 1] == 'z');
  b.consume(b.readable());  // fully consumed: cursors reset, large buffer released
  CHECK(b.readable() == 0 && b.capacity() == 0);
  p = b.prepare(1);
  CHECK(p != nullptr && b.writable() >= 1);
}

// ---------------------------------------------------------------------------
static void test_db_expiry() {
  Db db;
  db.set("a", Object::make_string("1"));
  db.set("b", Object::make_string("2"));
  db.set_expire("a", 1000);
  CHECK(db.find("a", 999) != nullptr);
  CHECK(db.find("a", 1000) == nullptr);  // expiry is inclusive
  CHECK(db.keys.find("a") == nullptr && db.expires.find("a") == nullptr);
  CHECK(db.expired_total == 1);
  CHECK(db.expire_at("b") == -1);
  db.set_expire("b", 5000);
  CHECK(db.expire_at("b") == 5000);
  db.set("b", Object::make_string("3"), /*keep_ttl=*/true);
  CHECK(db.expire_at("b") == 5000);
  db.set("b", Object::make_string("4"));
  CHECK(db.expire_at("b") == -1);  // overwrite clears the TTL

  for (int i = 0; i < 500; ++i) {
    std::string k = "v" + std::to_string(i);
    db.set(k, Object::make_string("x"));
    db.set_expire(k, 100);
  }
  db.set("live", Object::make_string("x"));
  std::size_t reaped = 0;
  for (int i = 0; i < 100 && db.expires.size() > 0; ++i) reaped += db.active_expire(200, 100000);
  CHECK(db.expires.size() == 0 && reaped == 500);
  CHECK(db.find("live", 200) != nullptr);
  db.clear();
  CHECK(db.size() == 0);
}

// ---------------------------------------------------------------------------
static void fill_db(Db& db) {
  db.set("str", Object::make_string(std::string("bin\0\r\nary", 9)));
  db.set("ttl", Object::make_string("x"));
  db.set_expire("ttl", 9000000000000LL);
  Object l = Object::make_list();
  for (int i = 0; i < 50; ++i) l.list().push_back("item" + std::to_string(i));
  db.set("list", std::move(l));
  Object h = Object::make_hash();
  for (int i = 0; i < 200; ++i) {
    std::string v = "v" + std::to_string(i);
    h.hash().try_emplace("f" + std::to_string(i), std::move(v));
  }
  db.set("hash", std::move(h));
  Object z = Object::make_zset();
  for (int i = 0; i < 100; ++i) z.zset().add("m" + std::to_string(i), i * 0.25 - 7);
  db.set("zset", std::move(z));
  db.set("gone", Object::make_string("x"));
  db.set_expire("gone", 100);  // already expired relative to the load time below
}

static void test_snapshot_roundtrip() {
  const char* tmpdir_env = std::getenv("TMPDIR");
  const std::string tmpdir = (tmpdir_env && *tmpdir_env) ? tmpdir_env : ".";
  const std::string path = tmpdir + "/mnemo-unit-" + std::to_string(::getpid()) + ".snap";
  Db src;
  fill_db(src);
  std::string err;
  CHECK(snapshot_save(src, path, &err));
  struct stat snap_stat {};
  CHECK(::stat(path.c_str(), &snap_stat) == 0);
  CHECK((snap_stat.st_mode & 0777) == 0600);
  CHECK(::chmod(path.c_str(), 0644) == 0);
  CHECK(snapshot_save(src, path, &err));  // replacement must also restore private mode
  CHECK(::stat(path.c_str(), &snap_stat) == 0);
  CHECK((snap_stat.st_mode & 0777) == 0600);

  Db dst;
  std::size_t loaded = 0;
  CHECK(snapshot_load(dst, path, /*now=*/1000, &loaded, &err));
  CHECK(loaded == 5);  // str, ttl, list, hash, zset; "gone" was already expired
  Object* s = dst.find("str", 1000);
  CHECK(s && s->str() == std::string("bin\0\r\nary", 9));
  CHECK(dst.expire_at("ttl") == 9000000000000LL);
  Object* l = dst.find("list", 1000);
  CHECK(l && l->list().size() == 50 && l->list()[49] == "item49");
  Object* h = dst.find("hash", 1000);
  CHECK(h && h->hash().size() == 200 && *h->hash().find("f123") == "v123");
  Object* z = dst.find("zset", 1000);
  CHECK(z && z->zset().size() == 100);
  double sc = 0;
  CHECK(z && z->zset().score_of("m40", &sc) && sc == 3.0);
  CHECK(z && z->zset().rank("m0") == 0 && z->zset().rank("m99") == 99);
  CHECK(dst.find("gone", 1000) == nullptr);

  // a missing file is not an error; trailing data must not be accepted.
  Db none;
  CHECK(snapshot_load(none, path + ".missing", 0, &loaded, &err) && loaded == 0);
  FILE* extra = std::fopen(path.c_str(), "ab");
  CHECK(extra != nullptr);
  if (extra) { std::fputc('x', extra); std::fclose(extra); }
  Db tailed;
  CHECK(!snapshot_load(tailed, path, 1000, &loaded, &err));
  CHECK(err.find("trailing") != std::string::npos);
  CHECK(snapshot_save(src, path, &err));  // restore a valid file for corruption tests
  FILE* f = std::fopen(path.c_str(), "r+b");
  CHECK(f != nullptr);
  if (f) {
    std::fseek(f, 20, SEEK_SET);
    int c = std::fgetc(f);
    std::fseek(f, 20, SEEK_SET);
    std::fputc(c ^ 0x55, f);
    std::fclose(f);
  }
  Db bad;
  CHECK(!snapshot_load(bad, path, 1000, &loaded, &err));
  CHECK(!err.empty());
  // truncation anywhere must also be caught
  f = std::fopen(path.c_str(), "rb");
  std::string content;
  if (f) {
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) content.append(buf, n);
    std::fclose(f);
  }
  for (std::size_t cut : {content.size() - 1, content.size() / 2, std::size_t{5}, std::size_t{0}}) {
    f = std::fopen(path.c_str(), "wb");
    std::fwrite(content.data(), 1, cut, f);
    std::fclose(f);
    Db t;
    CHECK(!snapshot_load(t, path, 1000, &loaded, &err));
  }
  std::remove(path.c_str());
}

static void test_crc32() {
  // standard check value for CRC-32/ISO-HDLC
  CHECK(crc32_update(0, "123456789", 9) == 0xCBF43926u);
  u32 a = crc32_update(0, "1234", 4);
  CHECK(crc32_update(a, "56789", 5) == 0xCBF43926u);  // incremental == one shot
}

int main() {
  rand_init();
  run("numbers", test_numbers);
  run("glob", test_glob);
  run("crc32", test_crc32);
  run("dict vs model (fuzz)", test_dict_matches_model);
  run("dict random_node + rehash", test_dict_random_node_and_rehash_budget);
  run("dict scan under churn", test_dict_scan);
  run("dict move", test_dict_move);
  run("zset vs model (fuzz)", test_zset_matches_model);
  run("resp parser", test_resp_parser);
  run("resp encoding", test_resp_encoding);
  run("bytebuf", test_bytebuf);
  run("db expiry", test_db_expiry);
  run("snapshot roundtrip + corruption", test_snapshot_roundtrip);
  std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
  return g_failed == 0 ? 0 : 1;
}
