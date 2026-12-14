#!/usr/bin/env python3
"""Small dependency-free RESP2 PING benchmark for memoriation.

Example:
  python3 bench/throughput.py --host 127.0.0.1 --port 6380 --requests 100000

This is a smoke benchmark, not a substitute for workload-specific profiling.
"""
import argparse
import socket
import time


def read_line(sock: socket.socket, buf: bytearray) -> bytes:
    while True:
        pos = buf.find(b"\r\n")
        if pos >= 0:
            line = bytes(buf[:pos])
            del buf[:pos + 2]
            return line
        chunk = sock.recv(65536)
        if not chunk:
            raise ConnectionError("server closed the connection during benchmark")
        buf.extend(chunk)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=6380)
    parser.add_argument("--requests", type=int, default=100000)
    parser.add_argument("--pipeline", type=int, default=256)
    args = parser.parse_args()
    if args.requests < 1 or args.pipeline < 1:
        parser.error("--requests and --pipeline must be positive")

    request = b"*1\r\n$4\r\nPING\r\n"
    buf = bytearray()
    completed = 0
    started = time.perf_counter()
    with socket.create_connection((args.host, args.port), timeout=10) as sock:
        sock.settimeout(30)
        while completed < args.requests:
            batch = min(args.pipeline, args.requests - completed)
            sock.sendall(request * batch)
            for _ in range(batch):
                if read_line(sock, buf) != b"+PONG":
                    raise RuntimeError("unexpected response while benchmarking PING")
            completed += batch
    elapsed = time.perf_counter() - started
    print(f"requests={completed}")
    print(f"elapsed_seconds={elapsed:.6f}")
    print(f"requests_per_second={completed / elapsed:.2f}")
    print(f"pipeline={args.pipeline}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
