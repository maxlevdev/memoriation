# Engineering notes

This document records the invariants that matter when changing memoriation. It distinguishes implemented behaviour from planned work.

## 1. Ownership and concurrency model

The server owns the database, clients, command dispatch, and housekeeping on one event-loop thread. A command handler may mutate the database directly because no second command handler runs concurrently. This is a deliberate ownership model, not a claim that the data structures are thread-safe.

The I/O backend is asynchronous from the server's perspective. Every receive/send submission retains a raw pointer to a client or buffer until its completion is dispatched. Therefore:

- A `Client` must not be freed while a receive or send operation is in flight.
- A `ByteBuf` allocation must not move while a receive operation writes into it.
- `ByteBuf::prepare()` must never be called while the backend owns a pointer into that buffer.
- Closing first calls `shutdown()` to abort pending socket I/O; final destruction waits until both in-flight flags clear.
- `input_yielded` prevents the server from arming another receive while complete commands remain in the current input buffer. This avoids changing the buffer's write cursor while a kernel receive could still target its former address.
- `deferred_input_queued` is the exactly-once membership bit for the server's deferred-input deque. A client is removed from that deque before it is freed; no queued raw pointer may outlive its `Client`.

## 2. Fairness and backpressure

`Config::max_commands_per_event` bounds the number of complete request frames dispatched for one client during a pass. The default is 128; the CLI accepts 1 through 65,536. Empty inline frames count toward the quantum too, so no-reply frames cannot bypass fairness accounting.

When a quantum is exhausted, the client is placed on a FIFO deferred-input queue. The event loop services at most 64 queued clients per turn and polls I/O with a zero timeout while deferred work remains. Every client receives one quantum per visit. If a reply is still in flight or output pressure is above the low-water mark, the client waits for its I/O completion before it is queued again. This is important: a scheduler continuation must never mutate a buffer still owned by an asynchronous backend.

The output path has a high-water pause, a low-water resume, and a hard disconnect threshold. These are currently compile-time constants in `src/server.cpp`: 64 MiB pause, 16 MiB resume, and 1 GiB hard cap. They are safety controls, not per-client memory reservations.

`INFO STATS` exposes `event_loop_input_yields`, `event_loop_deferred_clients`, and `max_commands_per_event`. A rise in the yield counter means command batches are being split; it does not by itself indicate overload. Correlate it with client latency, queue pressure, and CPU utilisation.

## 3. I/O backend contract

`IoBackend` presents accept/receive/send completions. The epoll implementation adapts readiness notifications by performing the pending syscall and emitting a completion. The io_uring implementation uses the kernel ABI directly and owns the submission/completion ring mappings.

A backend change must preserve these conditions:

1. Every submitted receive/send produces exactly one completion, including immediate failures.
2. The submitted buffer remains valid and unmoved until completion.
3. Accept remains armed or is re-armed after single-shot completion.
4. `forget(fd)` is called only when the server knows no operation is in flight.
5. Unsupported io_uring features or policy restrictions fail explicit `--backend io_uring` startup; they must not silently change an explicit request.

## 4. Keyspace and expiry

The keyspace and expiry index are separate incrementally rehashed dictionaries. Expiry timestamps are absolute Unix milliseconds. Reads perform lazy expiry; housekeeping samples volatile keys and removes expired entries. Avoid storing relative expiry durations in persistent formats.

Dictionary node addresses remain stable during rehash, but are invalidated by erasing the associated key or destroying the dictionary. Callers must not retain pointers across erase-capable operations.

## 5. Snapshot persistence and durability

The `MNEMO` snapshot format is project-specific and versioned independently of the server release. It stores key type, key bytes, absolute expiry timestamp, and type-specific payload, followed by a CRC-32 checksum. Writers create a temporary file with mode `0600`, flush and `fsync` it, then atomically rename it over the destination and `fsync` the parent directory. The loader validates the CRC and requires the checksum to be the exact end of the file; trailing bytes are rejected rather than silently ignored.

`SAVE` is synchronous. `BGSAVE` forks a child to write a copy-on-write view while the parent continues serving requests. Automatic save rules and shutdown save are configured separately. A successful snapshot only covers the state observed by that save; writes after the fork remain dirty and require a later save.

There is no AOF or replication in v0.3.0. Without a recent successful snapshot, recently acknowledged in-memory writes can be lost after process or device failure. Do not describe the current snapshot mechanism as transaction logging or point-in-time recovery.

## 6. Protocol and trust boundary

The parser returns `string_view` values into the input buffer. Those views are valid only until the associated bytes are consumed or the buffer is moved. RESP bulk payloads support binary data and are capped at 512 MiB; inline commands have a separate 64 KiB limit.

The default listener is loopback. `AUTH` is a password check, not encrypted transport. There is no TLS, ACL system, or hardened multi-tenant boundary. Keep the service local or protect it with an independently secured network layer.

## 7. Verification policy

- `make test`: unit tests plus real-socket integration tests.
- `make asan-test`: the same suite under AddressSanitizer and UndefinedBehaviorSanitizer where the runtime is supported.
- The integration harness runs the io_uring cases only when setup succeeds; skipped io_uring tests are not evidence that io_uring works on the current host.
- The empty-frame deferred-input regression test ensures that a pipeline which produces no replies still resumes and does not strand a client.
- Snapshot tests assert private file permissions, reject trailing bytes, and retain corruption/truncation checks.
- `bench/throughput.py` is a small PING pipeline smoke benchmark. Performance comparisons require identical hardware, compiler, flags, workload, and test conditions.

## 8. Deliberately deferred work

The next persistence milestone should be designed around replay-safe absolute expiries, torn-tail recovery, fsync policy, and snapshot/AOF handoff before enabling AOF by default. Replication, transactions, TLS, and multi-threaded command execution should each be separate architectural changes with their own correctness tests.
