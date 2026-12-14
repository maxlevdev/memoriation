# memoriation

**memoriation v0.3.0** is a compact, RESP2-oriented in-memory data server written in C++20. It is designed around a single-threaded ownership model, incremental data-structure maintenance, bounded client work, and interchangeable Linux I/O backends.

The project has no third-party runtime dependencies. It builds with a C++20 compiler and `make`, including Android/Termux environments that provide a compatible compiler.

> Compatibility note: memoriation implements a useful subset of Redis commands and RESP2. It is not a drop-in replacement for Redis. See [the implemented command list](#implemented-commands) and [known limitations](#known-limitations).

## Quick start

```sh
make
./bin/memoriation-server --port 6380
redis-cli -p 6380 SET hello world
redis-cli -p 6380 GET hello
```

The default bind address is `127.0.0.1`. Keep it local unless the server is placed behind a properly secured network boundary.

## Runtime configuration

| Option | Default | Description |
|---|---:|---|
| `--port N` | `6380` | TCP listen port |
| `--bind ADDR` | `127.0.0.1` | Bind address; `*` listens on all interfaces |
| `--backend NAME` | `auto` | `auto`, `epoll`, or `io_uring` |
| `--dbfile PATH` | `dump.mnemo` | Snapshot path |
| `--save SECS:CHANGES` | disabled | Repeatable background snapshot rule |
| `--maxclients N` | `10000` | Maximum accepted client count (also constrained by OS limits) |
| `--max-commands-per-event N` | `128` | Maximum commands processed for one client per input pass; range `1..65536` |
| `--requirepass PASS` | unset | Require `AUTH`; alternatively use `MNEMO_REQUIREPASS` |
| `--loglevel LEVEL` | `notice` | `debug`, `notice`, or `warning` |

Example for a smaller scheduling quantum:

```sh
./bin/memoriation-server --backend epoll --max-commands-per-event 64
```

## Implemented capabilities

### Data model and commands

- **Strings:** `GET`, `SET` (`NX`, `XX`, `EX`, `PX`, `KEEPTTL`), `SETNX`, `SETEX`, `PSETEX`, `MSET`, `MGET`, `INCR`, `DECR`, `INCRBY`, `DECRBY`, `APPEND`, `STRLEN`.
- **Keys and expiry:** `DEL`, `EXISTS`, `EXPIRE`, `PEXPIRE`, `TTL`, `PTTL`, `PERSIST`, `TYPE`, `KEYS`, `SCAN`, `RENAME`, `DBSIZE`, `FLUSHALL`.
- **Lists:** `LPUSH`, `RPUSH`, `LPOP`, `RPOP`, `LLEN`, `LRANGE`, `LINDEX`.
- **Hashes:** `HSET`, `HMSET`, `HGET`, `HMGET`, `HDEL`, `HEXISTS`, `HLEN`, `HGETALL`, `HKEYS`, `HVALS`, `HINCRBY`.
- **Sorted sets:** `ZADD`, `ZSCORE`, `ZRANK`, `ZREVRANK`, `ZCARD`, `ZREM`, `ZINCRBY`, `ZRANGE`, `ZREVRANGE`, `ZRANGEBYSCORE`, `ZCOUNT`.
- **Server/client:** `PING`, `ECHO`, `AUTH`, `SELECT` (database 0 only), `INFO`, `CONFIG GET`, `CONFIG RESETSTAT`, `CLIENT`, `COMMAND`, `TIME`, `SAVE`, `BGSAVE`, `LASTSAVE`, `SHUTDOWN`, `QUIT`.

### Engine design

- C++20, binary-safe values, RESP2 request parsing, inline commands, and pipelining.
- Incrementally rehashed hash tables; sorted sets use a skip list with spans for O(log n) rank and position operations.
- Lazy expiry on access plus active sampling from a 10 Hz housekeeping cycle.
- Per-client input scheduling quantum and a round-robin deferred-input queue. A long pipeline yields after a bounded batch; the event loop polls sockets between continuation batches, including when a request frame produces no reply.
- Output high/low watermarks and a hard backlog limit. A slow reader is paused rather than allowed to grow its output queue indefinitely.
- `INFO STATS` exposes `event_loop_input_yields`, `event_loop_deferred_clients`, and `max_commands_per_event` so scheduling pressure is observable.
- Snapshot persistence uses CRC-32, private `0600` files, file `fsync`, atomic rename, and parent-directory `fsync` where supported. The loader rejects truncated, corrupt, and trailing data. `BGSAVE` uses a forked copy-on-write process.

## I/O backends

| Backend | I/O model | Notes |
|---|---|---|
| `epoll` | Readiness; operations are completed by the backend | Portable default and the supported Termux path |
| `io_uring` | Native asynchronous completions using the Linux kernel ABI | Linux kernel and sandbox policy dependent; opt in explicitly |

Both implement the completion-style contract in `src/core/io_backend.h`. The server does not issue backend-specific socket operations. `auto` currently selects epoll; on Android it explicitly avoids `io_uring` because device sandbox policies commonly disallow ring setup.

## Build, test, and benchmark

```sh
make                 # release server
make test            # unit + socket-level integration tests
make asan-test       # AddressSanitizer + UndefinedBehaviorSanitizer
make clean
```

The integration suite exercises both backends when `io_uring` is available and skips that backend otherwise. GitHub Actions builds and tests with GCC and Clang; the Clang job also runs sanitizers.

A reproducible PING smoke benchmark is included. Start the server in one terminal, then run:

```sh
python3 bench/throughput.py --host 127.0.0.1 --port 6380 --requests 100000 --pipeline 256
```

This measures one client and one command type. It is a smoke benchmark, not a general performance claim; compare builds on the same device, compiler, flags, and workload.

## Known limitations

- No append-only file (AOF), replication, pub/sub, transactions, Lua, TLS, or multiple logical databases.
- Snapshot files use the project-specific `MNEMO` format, not Redis RDB. There is no AOF, replication, or point-in-time recovery between snapshots.
- I/O and command execution are single-threaded. The design favours predictable ownership and low synchronization overhead; the deferred scheduler improves cooperative fairness but does not make commands execute in parallel.
- Authentication does not encrypt traffic. Do not expose the server to untrusted networks.

## Engineering notes

See [docs/ENGINEERING.md](docs/ENGINEERING.md) for invariants, event-loop scheduling, buffer ownership, persistence semantics, and verification boundaries.

## License

MIT
