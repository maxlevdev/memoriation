# Changelog

## 0.3.0 — 2026-12-14

- Replaced send-completion-only pipeline continuation with a bounded FIFO deferred-input scheduler; at most 64 deferred clients are serviced per event-loop turn.
- Fixed a reproducible stall where more than 128 empty RESP inline frames could leave a client waiting forever despite no output being generated.
- Added observable scheduler metrics: `event_loop_deferred_clients` and `max_commands_per_event` in `INFO STATS`.
- Hardened snapshot writes with enforced `0600` permissions, file `fsync`, atomic replacement, and parent-directory `fsync`.
- Tightened snapshot validation so any bytes after the CRC checksum are rejected.
- Made `--save SECS:CHANGES` reject malformed and overflowing numeric arguments.
- Added regression coverage for no-reply pipeline continuation, snapshot permissions, and trailing-data rejection.
- Preserved the existing `MNEMO` snapshot v1 format; no compatibility migration is required.

## 0.2.0 — 2026-12-14

- Fixed Android/Termux entropy acquisition by using the Linux `getrandom` syscall when available, with the existing `/dev/urandom` fallback retained.
- Added a configurable per-client command quantum (`--max-commands-per-event`, default 128).
- Added `input_yielded` state to preserve receive-buffer ownership when a client has buffered commands remaining.
- Added `INFO STATS` metric `event_loop_input_yields` and exposed the fairness quantum through `CONFIG GET`.
- Hardened ByteBuf capacity growth against `size_t` overflow.
- Tightened `--maxclients` validation and made the snapshot unit test use `TMPDIR`.
- Added a large-pipeline regression test, GCC/Clang CI, a PING smoke benchmark, and engineering invariants documentation.
- Kept the MNEMO snapshot file format unchanged.
