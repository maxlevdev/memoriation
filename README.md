# memoriation

A small Redis-compatible in-memory data server, written from scratch in C++20.
Zero dependencies. One codebase that runs on **epoll or io_uring** (swappable at
startup), so the same binary works on a desktop Linux box and on Termux.

> Status: early (v0.1.0). Everything listed under "What works" is covered by
> tests; everything under "Not yet" is genuinely missing.

## Quick start

```sh
make                              # needs g++ (C++20) and make, nothing else
./bin/memoriation-server --port 6380    # speaks RESP2: use redis-cli, redis-py, ...
redis-cli -p 6380 set hello world
```

Options: `--bind`, `--backend auto|epoll|io_uring`, `--dbfile`, `--save SECS:CHANGES`,
`--maxclients`, `--requirepass` (or `MNEMO_REQUIREPASS`), `--loglevel`. See `--help`.

## What works

- **Types:** strings, lists, hashes, sorted sets (skip list with O(log n) rank).
- **Commands:** GET SET(NX/XX/EX/PX/KEEPTTL) SETNX SETEX PSETEX MSET MGET INCR DECR
  INCRBY DECRBY APPEND STRLEN · DEL EXISTS EXPIRE PEXPIRE TTL PTTL PERSIST TYPE KEYS
  SCAN RENAME DBSIZE FLUSHALL · LPUSH RPUSH LPOP RPOP LLEN LRANGE LINDEX · HSET HMSET
  HGET HMGET HDEL HEXISTS HLEN HGETALL HKEYS HVALS HINCRBY · ZADD ZSCORE ZRANK
  ZREVRANK ZCARD ZREM ZINCRBY ZRANGE ZREVRANGE ZRANGEBYSCORE ZCOUNT · PING ECHO
  AUTH SELECT INFO CONFIG CLIENT COMMAND TIME SAVE BGSAVE LASTSAVE SHUTDOWN QUIT
- **Expiry:** lazy on access plus active sampling from a 10 Hz cron.
- **Hash table:** incremental rehashing, so growth never stalls the loop; SCAN is
  safe while the table resizes.
- **Pipelining**, inline commands, binary-safe keys and values, 512 MB values.
- **Persistence:** CRC-checked snapshots (`SAVE`, forked `BGSAVE`, `--save` rules),
  atomic rename, refuses to start on a corrupt file.
- **Backpressure:** a client that stops reading is paused instead of buffering
  without bound; slow readers cannot stall other clients.

## I/O backends

| backend    | model                          | notes                                        |
|------------|--------------------------------|----------------------------------------------|
| `epoll`    | readiness, emulated completions| default for `auto`; works everywhere        |
| `io_uring` | native completions (raw ABI)   | Linux 5.11+, no liburing; opt in explicitly  |

Both sit behind one completion-style interface (`src/core/io_backend.h`); the server
never sees the difference. On Android/Termux `auto` always picks epoll.

## Tests

```sh
make test         # unit tests + integration tests (every test runs on both backends)
make asan-test    # the same under AddressSanitizer + UBSan
```

Integration tests start the real server and talk raw RESP over sockets.

## Not yet

AOF, replication, pub/sub, transactions, Lua, TLS, multiple databases, multi-threaded
I/O, and a published benchmark. The snapshot format is memoriation's own, not Redis RDB.
Do not expose it to untrusted networks (default bind is 127.0.0.1).

## License

MIT
