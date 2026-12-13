// Point-in-time snapshots.
//
// File format ("MNEMO" v1), all integers little-endian:
//   "MNEMO" u8(version=1)
//   { 0x01 u8(type) str(key) i64(expire_ms or -1) <payload> } *
//   0xFF u32(crc32 of every preceding byte)
// payload by type:  string: str
//                   list:   u32 n, n x str
//                   hash:   u32 n, n x (str field, str value)
//                   zset:   u32 n, n x (str member, f64 score as u64 bits)
// str = u32 length + bytes.
//
// Writes go to "<path>.tmp.<pid>", are fsync'ed, then rename(2)'d over <path>,
// so a crash never leaves a half-written snapshot in place.
#pragma once

#include <string>

#include "../store/db.h"

namespace mnemo {

bool snapshot_save(Db& db, const std::string& path, std::string* err);
// Loads a snapshot into an (empty) Db, skipping keys already expired at `now`.
bool snapshot_load(Db& db, const std::string& path, i64 now, std::size_t* loaded, std::string* err);

u32 crc32_update(u32 crc, const void* data, std::size_t n);

}  // namespace mnemo
