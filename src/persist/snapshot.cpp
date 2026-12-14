#include "snapshot.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace mnemo {

namespace {

constexpr u8 kOpKey = 0x01;
constexpr u8 kOpEof = 0xFF;
constexpr u8 kVersion = 1;

constexpr std::array<u32, 256> make_crc_table() {
  std::array<u32, 256> t{};
  for (u32 i = 0; i < 256; ++i) {
    u32 c = i;
    for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    t[i] = c;
  }
  return t;
}
constexpr auto kCrcTable = make_crc_table();

bool fsync_parent_directory(const std::string& path, std::string* err) {
  const std::size_t slash = path.find_last_of('/');
  const std::string dir = slash == std::string::npos ? "." :
                          slash == 0 ? "/" : path.substr(0, slash);
  int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_DIRECTORY
  flags |= O_DIRECTORY;
#endif
  const int fd = ::open(dir.c_str(), flags);
  if (fd < 0) {
    if (err) *err = "cannot open snapshot directory " + dir + ": " + std::strerror(errno);
    return false;
  }
  const bool ok = ::fsync(fd) == 0;
  const int saved_errno = errno;
  ::close(fd);
  if (!ok && err)
    *err = "cannot fsync snapshot directory " + dir + ": " + std::strerror(saved_errno);
  return ok;
}

struct Writer {
  FILE* f;
  u32 crc = 0;
  bool ok = true;

  void put(const void* p, std::size_t n) {
    if (!ok || n == 0) return;
    crc = crc32_update(crc, p, n);
    if (std::fwrite(p, 1, n, f) != n) ok = false;
  }
  void put_u8(u8 v) { put(&v, 1); }
  void put_u32(u32 v) {
    u8 b[4] = {static_cast<u8>(v), static_cast<u8>(v >> 8), static_cast<u8>(v >> 16),
               static_cast<u8>(v >> 24)};
    put(b, 4);
  }
  void put_u64(u64 v) {
    u8 b[8];
    for (int i = 0; i < 8; ++i) b[i] = static_cast<u8>(v >> (8 * i));
    put(b, 8);
  }
  void put_str(std::string_view s) {
    if (s.size() > 0xFFFFFFFFull) {
      ok = false;
      return;
    }
    put_u32(static_cast<u32>(s.size()));
    put(s.data(), s.size());
  }
};

struct Reader {
  FILE* f;
  u64 remaining;
  u32 crc = 0;
  bool ok = true;

  bool get(void* p, std::size_t n) {
    if (!ok) return false;
    if (n == 0) return true;
    if (n > remaining || std::fread(p, 1, n, f) != n) {
      ok = false;
      return false;
    }
    remaining -= n;
    crc = crc32_update(crc, p, n);
    return true;
  }
  u8 get_u8() {
    u8 v = 0;
    get(&v, 1);
    return v;
  }
  u32 get_u32() {
    u8 b[4] = {0, 0, 0, 0};
    get(b, 4);
    return static_cast<u32>(b[0]) | static_cast<u32>(b[1]) << 8 | static_cast<u32>(b[2]) << 16 |
           static_cast<u32>(b[3]) << 24;
  }
  u64 get_u64() {
    u8 b[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    get(b, 8);
    u64 v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<u64>(b[i]) << (8 * i);
    return v;
  }
  bool get_str(std::string& out) {
    u32 n = get_u32();
    if (!ok || n > remaining) {
      ok = false;
      return false;
    }
    out.resize(n);
    return get(out.data(), n);
  }
  // A count of items that each occupy at least `min_item` bytes must fit in
  // what is left of the file; this stops corrupt counts from allocating wildly.
  bool plausible(u32 count, u64 min_item) {
    if (static_cast<u64>(count) * min_item > remaining) ok = false;
    return ok;
  }
};

}  // namespace

u32 crc32_update(u32 crc, const void* data, std::size_t n) {
  const auto* p = static_cast<const u8*>(data);
  crc = ~crc;
  for (std::size_t i = 0; i < n; ++i) crc = kCrcTable[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

bool snapshot_save(Db& db, const std::string& path, std::string* err) {
  const std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(getpid()));
  int file_flags = O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC;
#ifdef O_NOFOLLOW
  file_flags |= O_NOFOLLOW;
#endif
  const int fd = ::open(tmp.c_str(), file_flags, 0600);
  if (fd < 0) {
    if (err) *err = "cannot create " + tmp + ": " + std::strerror(errno);
    return false;
  }
  // Existing snapshots may have been created under a permissive umask; enforce
  // private permissions on every replacement, not only on first creation.
  if (::fchmod(fd, 0600) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    ::unlink(tmp.c_str());
    if (err) *err = "cannot secure " + tmp + ": " + std::strerror(saved_errno);
    return false;
  }
  FILE* f = ::fdopen(fd, "wb");
  if (!f) {
    const int saved_errno = errno;
    ::close(fd);
    ::unlink(tmp.c_str());
    if (err) *err = "cannot open stream for " + tmp + ": " + std::strerror(saved_errno);
    return false;
  }
  Writer w{f};
  w.put("MNEMO", 5);
  w.put_u8(kVersion);

  db.keys.for_each([&](const std::string& key, Object& obj) {
    if (!w.ok) return;
    w.put_u8(kOpKey);
    w.put_u8(static_cast<u8>(obj.type()));
    w.put_str(key);
    w.put_u64(static_cast<u64>(db.expire_at(key)));
    switch (obj.type()) {
      case Object::Type::String:
        w.put_str(obj.str());
        break;
      case Object::Type::List:
        w.put_u32(static_cast<u32>(obj.list().size()));
        for (const std::string& s : obj.list()) w.put_str(s);
        break;
      case Object::Type::Hash:
        w.put_u32(static_cast<u32>(obj.hash().size()));
        obj.hash().for_each([&](const std::string& field, std::string& value) {
          w.put_str(field);
          w.put_str(value);
        });
        break;
      case Object::Type::ZSet: {
        ZSet& z = obj.zset();
        w.put_u32(static_cast<u32>(z.size()));
        for (ZSet::Node* x = z.first(); x; x = x->level[0].forward) {
          w.put_str(x->member);
          u64 bits;
          std::memcpy(&bits, &x->score, sizeof bits);
          w.put_u64(bits);
        }
        break;
      }
    }
  });

  w.put_u8(kOpEof);
  if (w.ok) {  // the checksum itself is not part of the checksummed bytes
    u32 c = w.crc;
    u8 b[4] = {static_cast<u8>(c), static_cast<u8>(c >> 8), static_cast<u8>(c >> 16),
               static_cast<u8>(c >> 24)};
    if (std::fwrite(b, 1, 4, f) != 4) w.ok = false;
  }
  if (w.ok && std::fflush(f) != 0) w.ok = false;
  if (w.ok && ::fsync(::fileno(f)) != 0) w.ok = false;
  if (std::fclose(f) != 0) w.ok = false;
  if (!w.ok) {
    if (err) *err = std::string("write failed: ") + std::strerror(errno);
    ::unlink(tmp.c_str());
    return false;
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    if (err) *err = std::string("rename failed: ") + std::strerror(errno);
    ::unlink(tmp.c_str());
    return false;
  }
  // fsync(file) protects contents; fsync(parent) makes the rename durable
  // across a sudden power loss on filesystems that honour directory fsync.
  return fsync_parent_directory(path, err);
}

bool snapshot_load(Db& db, const std::string& path, i64 now, std::size_t* loaded,
                   std::string* err) {
  if (loaded) *loaded = 0;
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) {
    if (errno == ENOENT) return true;  // nothing to load is not an error
    if (err) *err = "cannot stat " + path + ": " + std::strerror(errno);
    return false;
  }
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    if (err) *err = "cannot open " + path + ": " + std::strerror(errno);
    return false;
  }
  Reader r{f, static_cast<u64>(st.st_size)};
  auto fail = [&](const char* why) {
    if (err) *err = std::string(why);
    std::fclose(f);
    return false;
  };

  char magic[5] = {};
  if (!r.get(magic, 5) || std::memcmp(magic, "MNEMO", 5) != 0) return fail("not a mnemo snapshot");
  if (r.get_u8() != kVersion || !r.ok) return fail("unsupported snapshot version");

  std::size_t count = 0;
  for (;;) {
    const u8 op = r.get_u8();
    if (!r.ok) return fail("truncated snapshot");
    if (op == kOpEof) {
      const u32 computed = r.crc;
      u8 b[4];
      if (r.remaining < 4 || std::fread(b, 1, 4, f) != 4) return fail("truncated checksum");
      if (r.remaining != 4) return fail("unexpected trailing bytes after checksum");
      u32 stored = static_cast<u32>(b[0]) | static_cast<u32>(b[1]) << 8 |
                   static_cast<u32>(b[2]) << 16 | static_cast<u32>(b[3]) << 24;
      if (stored != computed) return fail("checksum mismatch (snapshot is corrupt)");
      break;
    }
    if (op != kOpKey) return fail("unknown record type");

    const u8 type = r.get_u8();
    std::string key;
    r.get_str(key);
    const i64 exp = static_cast<i64>(r.get_u64());
    if (!r.ok) return fail("truncated snapshot");

    Object obj;
    switch (type) {
      case 0: {
        std::string s;
        r.get_str(s);
        obj.v.emplace<0>(std::move(s));
        break;
      }
      case 1: {
        u32 n = r.get_u32();
        if (!r.plausible(n, 4)) return fail("corrupt list length");
        obj = Object::make_list();
        for (u32 i = 0; i < n && r.ok; ++i) {
          std::string s;
          r.get_str(s);
          obj.list().push_back(std::move(s));
        }
        break;
      }
      case 2: {
        u32 n = r.get_u32();
        if (!r.plausible(n, 8)) return fail("corrupt hash length");
        obj = Object::make_hash();
        for (u32 i = 0; i < n && r.ok; ++i) {
          std::string field, value;
          r.get_str(field);
          r.get_str(value);
          obj.hash().try_emplace(field, std::move(value));
        }
        break;
      }
      case 3: {
        u32 n = r.get_u32();
        if (!r.plausible(n, 12)) return fail("corrupt zset length");
        obj = Object::make_zset();
        for (u32 i = 0; i < n && r.ok; ++i) {
          std::string member;
          r.get_str(member);
          u64 bits = r.get_u64();
          double score;
          std::memcpy(&score, &bits, sizeof score);
          obj.zset().add(member, score);
        }
        break;
      }
      default:
        return fail("unknown value type");
    }
    if (!r.ok) return fail("truncated snapshot");

    if (exp >= 0 && exp <= now) continue;  // already expired
    db.set(key, std::move(obj));
    if (exp >= 0) db.set_expire(key, exp);
    ++count;
  }
  std::fclose(f);
  if (loaded) *loaded = count;
  return true;
}

}  // namespace mnemo
