#!/usr/bin/env python3
"""mnemo integration tests.

Spawns the real server binary and talks to it over raw sockets (no client
library, so nothing to install). Every test class runs once per I/O backend;
the io_uring variants are skipped automatically when the kernel or sandbox
does not allow io_uring.

    python3 tests/integration.py --server ./bin/mnemo-server
"""
import argparse
import os
import random
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

SERVER = "./bin/mnemo-server"
SANITIZER_RE = re.compile(r"AddressSanitizer|runtime error|LeakSanitizer|ThreadSanitizer")


# ---------------------------------------------------------------------------
# tiny RESP client
# ---------------------------------------------------------------------------
class RespError(Exception):
    pass


def encode(*args):
    out = [b"*%d\r\n" % len(args)]
    for a in args:
        if not isinstance(a, bytes):
            a = str(a).encode()
        out.append(b"$%d\r\n%s\r\n" % (len(a), a))
    return b"".join(out)


class Client:
    def __init__(self, port, timeout=10):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send(self, *args):
        self.sock.sendall(encode(*args))

    def send_raw(self, data):
        self.sock.sendall(data)

    def _fill(self):
        chunk = self.sock.recv(1 << 20)
        if not chunk:
            raise ConnectionError("server closed the connection")
        self.buf += chunk

    def _line(self):
        while True:
            i = self.buf.find(b"\r\n")
            if i >= 0:
                line = bytes(self.buf[:i])
                del self.buf[: i + 2]
                return line
            self._fill()

    def _exact(self, n):
        while len(self.buf) < n:
            self._fill()
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def reply(self):
        line = self._line()
        t, rest = line[:1], line[1:]
        if t == b"+":
            return rest.decode()
        if t == b"-":
            return RespError(rest.decode())
        if t == b":":
            return int(rest)
        if t == b"$":
            n = int(rest)
            if n < 0:
                return None
            data = self._exact(n + 2)
            assert data.endswith(b"\r\n")
            return data[:-2]
        if t == b"*":
            n = int(rest)
            if n < 0:
                return None
            return [self.reply() for _ in range(n)]
        raise AssertionError("bad reply type %r" % line)

    def call(self, *args):
        self.send(*args)
        return self.reply()


# ---------------------------------------------------------------------------
# server fixture
# ---------------------------------------------------------------------------
def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class ServerProc:
    def __init__(self, backend, workdir, extra=None, dbfile="dump.mnemo"):
        self.port = free_port()
        self.backend = backend
        self.dbfile = os.path.join(workdir, dbfile)
        self.logpath = os.path.join(workdir, "server-%d.log" % self.port)
        self.extra = extra or []
        self.proc = None

    def start(self):
        self.log = open(self.logpath, "wb")
        cmd = [SERVER, "--port", str(self.port), "--backend", self.backend,
               "--dbfile", self.dbfile] + self.extra
        self.proc = subprocess.Popen(cmd, stderr=self.log, stdout=self.log)
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.proc.poll() is not None:
                break
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.5).close()
                return True
            except OSError:
                time.sleep(0.05)
        return False

    def client(self):
        return Client(self.port)

    def stop(self, sig=signal.SIGTERM, timeout=10):
        if self.proc is None:
            return None
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        try:
            code = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            code = "timeout"
        self.log.close()
        self.proc = None
        return code

    def log_text(self):
        try:
            with open(self.logpath, "rb") as f:
                return f.read().decode(errors="replace")
        except OSError:
            return ""


_uring_ok = None


def uring_available():
    global _uring_ok
    if _uring_ok is None:
        with tempfile.TemporaryDirectory() as d:
            sp = ServerProc("io_uring", d)
            _uring_ok = sp.start()
            sp.stop()
    return _uring_ok


# ---------------------------------------------------------------------------
# test base
# ---------------------------------------------------------------------------
class Base(unittest.TestCase):
    backend = "epoll"
    server_args = []

    def setUp(self):
        if self.backend == "io_uring" and not uring_available():
            self.skipTest("io_uring is not available here")
        self.tmp = tempfile.TemporaryDirectory()
        self.srv = ServerProc(self.backend, self.tmp.name, list(self.server_args))
        self.assertTrue(self.srv.start(), "server failed to start:\n" + self.srv.log_text())
        self.c = self.srv.client()

    def tearDown(self):
        if getattr(self, "c", None):
            self.c.close()
        if getattr(self, "srv", None):
            self.srv.stop()
            log = self.srv.log_text()
            self.assertIsNone(SANITIZER_RE.search(log), "sanitizer report:\n" + log[-3000:])
        if getattr(self, "tmp", None):
            self.tmp.cleanup()

    def restart(self, extra=None):
        self.c.close()
        self.srv.stop()
        if extra is not None:
            self.srv.extra = extra
        self.srv.port = free_port()
        self.assertTrue(self.srv.start(), "restart failed:\n" + self.srv.log_text())
        self.c = self.srv.client()


def ok(test, reply):
    test.assertEqual(reply, "OK")


def is_err(reply, prefix=""):
    return isinstance(reply, RespError) and str(reply).startswith(prefix)


# ---------------------------------------------------------------------------
# tests
# ---------------------------------------------------------------------------
class BasicsTests(Base):
    def test_ping_echo(self):
        self.assertEqual(self.c.call("PING"), "PONG")
        self.assertEqual(self.c.call("ping", "hello"), b"hello")
        self.assertEqual(self.c.call("ECHO", b"a\r\nb\x00c"), b"a\r\nb\x00c")

    def test_inline_commands(self):
        self.c.send_raw(b"PING\r\nSET foo bar\r\nGET foo\r\n\r\n")
        self.assertEqual(self.c.reply(), "PONG")
        self.assertEqual(self.c.reply(), "OK")
        self.assertEqual(self.c.reply(), b"bar")

    def test_unknown_and_arity(self):
        self.assertTrue(is_err(self.c.call("NOSUCH"), "ERR unknown command"))
        self.assertTrue(is_err(self.c.call("GET"), "ERR wrong number of arguments"))
        self.assertTrue(is_err(self.c.call("GET", "a", "b"), "ERR wrong number of arguments"))
        self.assertEqual(self.c.call("PING"), "PONG")  # connection survives errors

    def test_info_reports_backend(self):
        info = self.c.call("INFO").decode()
        self.assertIn("io_backend:" + self.backend, info)
        self.assertIn("connected_clients:1", info)

    def test_select_and_client(self):
        ok(self, self.c.call("SELECT", 0))
        self.assertTrue(is_err(self.c.call("SELECT", 1)))
        ok(self, self.c.call("CLIENT", "SETNAME", "tester"))
        self.assertEqual(self.c.call("CLIENT", "GETNAME"), b"tester")
        self.assertIsInstance(self.c.call("CLIENT", "ID"), int)

    def test_config_get(self):
        r = self.c.call("CONFIG", "GET", "port")
        self.assertEqual(r, [b"port", str(self.srv.port).encode()])
        quantum = self.c.call("CONFIG", "GET", "max-commands-per-event")
        self.assertEqual(quantum, [b"max-commands-per-event", b"128"])
        self.assertEqual(self.c.call("CONFIG", "GET", "nosuchparam"), [])


class StringTests(Base):
    def test_set_get_overwrite(self):
        ok(self, self.c.call("SET", "k", "v1"))
        self.assertEqual(self.c.call("GET", "k"), b"v1")
        ok(self, self.c.call("SET", "k", "v2"))
        self.assertEqual(self.c.call("GET", "k"), b"v2")
        self.assertIsNone(self.c.call("GET", "missing"))

    def test_binary_safe(self):
        blob = bytes(range(256)) * 4
        ok(self, self.c.call("SET", b"k\x00ey", blob))
        self.assertEqual(self.c.call("GET", b"k\x00ey"), blob)
        ok(self, self.c.call("SET", "empty", ""))
        self.assertEqual(self.c.call("GET", "empty"), b"")

    def test_nx_xx(self):
        ok(self, self.c.call("SET", "a", "1", "NX"))
        self.assertIsNone(self.c.call("SET", "a", "2", "NX"))
        self.assertEqual(self.c.call("GET", "a"), b"1")
        self.assertIsNone(self.c.call("SET", "b", "1", "XX"))
        ok(self, self.c.call("SET", "a", "3", "XX"))
        self.assertEqual(self.c.call("GET", "a"), b"3")
        self.assertTrue(is_err(self.c.call("SET", "a", "1", "NX", "XX"), "ERR syntax"))
        self.assertEqual(self.c.call("SETNX", "n", "x"), 1)
        self.assertEqual(self.c.call("SETNX", "n", "y"), 0)

    def test_set_with_expiry_options(self):
        ok(self, self.c.call("SET", "k", "v", "EX", 100))
        self.assertIn(self.c.call("TTL", "k"), (99, 100))
        ok(self, self.c.call("SET", "k", "v", "KEEPTTL"))
        self.assertIn(self.c.call("TTL", "k"), (99, 100))
        ok(self, self.c.call("SET", "k", "v"))  # plain SET clears the TTL
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertTrue(is_err(self.c.call("SET", "k", "v", "EX", 0), "ERR invalid expire"))
        self.assertTrue(is_err(self.c.call("SET", "k", "v", "EX", "abc"), "ERR value is not"))
        ok(self, self.c.call("SETEX", "e", 50, "x"))
        self.assertIn(self.c.call("PTTL", "e"), range(49000, 50001))
        ok(self, self.c.call("PSETEX", "p", 5000, "x"))
        self.assertTrue(0 < self.c.call("PTTL", "p") <= 5000)

    def test_mset_mget(self):
        ok(self, self.c.call("MSET", "a", "1", "b", "2", "c", "3"))
        self.assertEqual(self.c.call("MGET", "a", "x", "c"), [b"1", None, b"3"])
        self.assertTrue(is_err(self.c.call("MSET", "a", "1", "b"), "ERR wrong number"))
        self.c.call("LPUSH", "lst", "x")
        self.assertEqual(self.c.call("MGET", "lst"), [None])  # wrong type reads as nil

    def test_counters(self):
        self.assertEqual(self.c.call("INCR", "n"), 1)
        self.assertEqual(self.c.call("INCRBY", "n", 41), 42)
        self.assertEqual(self.c.call("DECR", "n"), 41)
        self.assertEqual(self.c.call("DECRBY", "n", 50), -9)
        self.assertEqual(self.c.call("GET", "n"), b"-9")
        ok(self, self.c.call("SET", "big", str(2**63 - 1)))
        self.assertTrue(is_err(self.c.call("INCR", "big"), "ERR increment or decrement would overflow"))
        ok(self, self.c.call("SET", "s", "abc"))
        self.assertTrue(is_err(self.c.call("INCR", "s"), "ERR value is not an integer"))
        ok(self, self.c.call("SET", "z", "007"))
        self.assertTrue(is_err(self.c.call("INCR", "z"), "ERR value is not an integer"))

    def test_append_strlen(self):
        self.assertEqual(self.c.call("APPEND", "k", "Hello"), 5)
        self.assertEqual(self.c.call("APPEND", "k", " World"), 11)
        self.assertEqual(self.c.call("STRLEN", "k"), 11)
        self.assertEqual(self.c.call("STRLEN", "none"), 0)
        self.assertEqual(self.c.call("GET", "k"), b"Hello World")

    def test_wrong_type(self):
        self.c.call("LPUSH", "l", "x")
        self.assertTrue(is_err(self.c.call("GET", "l"), "WRONGTYPE"))
        self.assertTrue(is_err(self.c.call("INCR", "l"), "WRONGTYPE"))
        self.assertTrue(is_err(self.c.call("APPEND", "l", "x"), "WRONGTYPE"))
        ok(self, self.c.call("SET", "s", "x"))
        self.assertTrue(is_err(self.c.call("LPUSH", "s", "x"), "WRONGTYPE"))
        self.assertTrue(is_err(self.c.call("HSET", "s", "f", "v"), "WRONGTYPE"))
        self.assertTrue(is_err(self.c.call("ZADD", "s", 1, "m"), "WRONGTYPE"))


class KeyTests(Base):
    def test_del_exists(self):
        self.c.call("MSET", "a", 1, "b", 2, "c", 3)
        self.assertEqual(self.c.call("EXISTS", "a", "b", "zz", "a"), 3)
        self.assertEqual(self.c.call("DEL", "a", "b", "zz"), 2)
        self.assertEqual(self.c.call("EXISTS", "a"), 0)
        self.assertEqual(self.c.call("DBSIZE"), 1)

    def test_expire_family(self):
        ok(self, self.c.call("SET", "k", "v"))
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertEqual(self.c.call("TTL", "none"), -2)
        self.assertEqual(self.c.call("EXPIRE", "k", 100), 1)
        self.assertIn(self.c.call("TTL", "k"), (99, 100))
        self.assertEqual(self.c.call("PERSIST", "k"), 1)
        self.assertEqual(self.c.call("PERSIST", "k"), 0)
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertEqual(self.c.call("PEXPIRE", "k", 60000), 1)
        self.assertTrue(59000 < self.c.call("PTTL", "k") <= 60000)
        self.assertEqual(self.c.call("EXPIRE", "none", 10), 0)
        self.assertEqual(self.c.call("EXPIRE", "k", -1), 1)  # in the past: deleted
        self.assertIsNone(self.c.call("GET", "k"))

    def test_type(self):
        self.c.call("SET", "s", "x")
        self.c.call("LPUSH", "l", "x")
        self.c.call("HSET", "h", "f", "v")
        self.c.call("ZADD", "z", 1, "m")
        got = [self.c.call("TYPE", k) for k in ("s", "l", "h", "z", "none")]
        self.assertEqual(got, ["string", "list", "hash", "zset", "none"])

    def test_keys_glob(self):
        for k in ("hello", "hallo", "hxllo", "h\u00e9llo".encode(), "world", "h[x"):
            self.c.call("SET", k, 1)
        def keys(p):
            return sorted(self.c.call("KEYS", p))
        self.assertEqual(keys("h?llo"), sorted([b"hello", b"hallo", b"hxllo", "h\u00e9llo".encode()][:3]) +
                         ([] if False else []) or keys("h?llo"))
        self.assertEqual(sorted(self.c.call("KEYS", "h[ae]llo")), [b"hallo", b"hello"])
        self.assertEqual(sorted(self.c.call("KEYS", "h[^e]llo")), [b"hallo", b"hxllo"])
        self.assertEqual(sorted(self.c.call("KEYS", "h[a-e]llo")), [b"hallo", b"hello"])
        self.assertEqual(self.c.call("KEYS", "wor*"), [b"world"])
        self.assertEqual(len(self.c.call("KEYS", "*")), 6)
        self.assertEqual(self.c.call("KEYS", "nomatch*"), [])
        self.assertEqual(self.c.call("KEYS", "h\\[x"), [b"h[x"])

    def test_scan_visits_everything(self):
        n = 3000
        for i in range(0, n, 100):
            self.c.send_raw(b"".join(encode("SET", "key:%d" % j, j) for j in range(i, i + 100)))
            for _ in range(100):
                self.c.reply()
        seen, cursor, rounds = set(), b"0", 0
        while True:
            cursor, batch = self.c.call("SCAN", cursor, "COUNT", 50)
            seen.update(batch)
            rounds += 1
            if cursor == b"0":
                break
        self.assertEqual(len(seen), n)
        self.assertGreater(rounds, 5)
        cursor, got = b"0", set()
        while True:
            cursor, batch = self.c.call("SCAN", cursor, "MATCH", "key:1*", "COUNT", 100)
            got.update(batch)
            if cursor == b"0":
                break
        expect = {("key:%d" % j).encode() for j in range(n) if str(j).startswith("1")}
        self.assertEqual(got, expect)
        self.assertTrue(is_err(self.c.call("SCAN", "abc"), "ERR invalid cursor"))

    def test_scan_survives_growth(self):
        # keys that exist for the whole scan must be seen even while the table resizes
        for j in range(500):
            self.c.call("SET", "stable:%d" % j, 1)
        seen, cursor, extra = set(), b"0", 0
        while True:
            cursor, batch = self.c.call("SCAN", cursor, "COUNT", 20)
            seen.update(batch)
            for _ in range(40):  # churn: insert while scanning
                self.c.call("SET", "churn:%d" % extra, 1)
                extra += 1
            if cursor == b"0":
                break
        for j in range(500):
            self.assertIn(("stable:%d" % j).encode(), seen)

    def test_rename_flush(self):
        ok(self, self.c.call("SET", "a", "1", "EX", 100))
        ok(self, self.c.call("RENAME", "a", "b"))
        self.assertIsNone(self.c.call("GET", "a"))
        self.assertEqual(self.c.call("GET", "b"), b"1")
        self.assertIn(self.c.call("TTL", "b"), (99, 100))  # TTL travels with the key
        self.assertTrue(is_err(self.c.call("RENAME", "nokey", "x"), "ERR no such key"))
        ok(self, self.c.call("FLUSHALL"))
        self.assertEqual(self.c.call("DBSIZE"), 0)


class ExpiryTests(Base):
    def test_lazy_expiry(self):
        ok(self, self.c.call("SET", "k", "v", "PX", 80))
        self.assertEqual(self.c.call("GET", "k"), b"v")
        time.sleep(0.15)
        self.assertIsNone(self.c.call("GET", "k"))
        self.assertEqual(self.c.call("EXISTS", "k"), 0)

    def test_active_expiry_without_access(self):
        for i in range(200):
            self.c.call("SET", "t:%d" % i, 1, "PX", 100)
        self.c.call("SET", "forever", 1)
        time.sleep(0.8)  # nobody touches the keys; the cron must reap them
        self.assertEqual(self.c.call("DBSIZE"), 1)
        info = self.c.call("INFO", "stats").decode()
        m = re.search(r"expired_keys:(\d+)", info)
        self.assertGreaterEqual(int(m.group(1)), 200)


class ListTests(Base):
    def test_push_pop_range(self):
        self.assertEqual(self.c.call("RPUSH", "l", "a", "b", "c"), 3)
        self.assertEqual(self.c.call("LPUSH", "l", "x", "y"), 5)
        self.assertEqual(self.c.call("LRANGE", "l", 0, -1), [b"y", b"x", b"a", b"b", b"c"])
        self.assertEqual(self.c.call("LRANGE", "l", -2, -1), [b"b", b"c"])
        self.assertEqual(self.c.call("LRANGE", "l", 10, 20), [])
        self.assertEqual(self.c.call("LRANGE", "l", 1, 100), [b"x", b"a", b"b", b"c"])
        self.assertEqual(self.c.call("LINDEX", "l", 0), b"y")
        self.assertEqual(self.c.call("LINDEX", "l", -1), b"c")
        self.assertIsNone(self.c.call("LINDEX", "l", 99))
        self.assertEqual(self.c.call("LLEN", "l"), 5)
        self.assertEqual(self.c.call("LPOP", "l"), b"y")
        self.assertEqual(self.c.call("RPOP", "l"), b"c")
        self.assertEqual(self.c.call("LPOP", "l", 2), [b"x", b"a"])
        self.assertEqual(self.c.call("RPOP", "l", 5), [b"b"])
        self.assertEqual(self.c.call("EXISTS", "l"), 0)  # empty lists vanish
        self.assertIsNone(self.c.call("LPOP", "l"))
        self.assertEqual(self.c.call("LLEN", "l"), 0)


class HashTests(Base):
    def test_basic(self):
        self.assertEqual(self.c.call("HSET", "h", "a", 1, "b", 2), 2)
        self.assertEqual(self.c.call("HSET", "h", "a", 10, "c", 3), 1)
        self.assertEqual(self.c.call("HGET", "h", "a"), b"10")
        self.assertIsNone(self.c.call("HGET", "h", "zz"))
        self.assertEqual(self.c.call("HLEN", "h"), 3)
        self.assertEqual(self.c.call("HEXISTS", "h", "b"), 1)
        self.assertEqual(self.c.call("HMGET", "h", "a", "zz", "c"), [b"10", None, b"3"])
        flat = self.c.call("HGETALL", "h")
        self.assertEqual(dict(zip(flat[::2], flat[1::2])), {b"a": b"10", b"b": b"2", b"c": b"3"})
        self.assertEqual(sorted(self.c.call("HKEYS", "h")), [b"a", b"b", b"c"])
        self.assertEqual(sorted(self.c.call("HVALS", "h")), [b"10", b"2", b"3"])
        self.assertEqual(self.c.call("HINCRBY", "h", "a", 5), 15)
        self.assertEqual(self.c.call("HINCRBY", "h", "new", 7), 7)
        self.assertEqual(self.c.call("HDEL", "h", "a", "b", "nope"), 2)
        self.assertEqual(self.c.call("HDEL", "h", "c", "new"), 2)
        self.assertEqual(self.c.call("EXISTS", "h"), 0)
        self.assertEqual(self.c.call("HGETALL", "h"), [])
        ok(self, self.c.call("HMSET", "h2", "x", 1, "y", 2))
        self.assertEqual(self.c.call("HLEN", "h2"), 2)

    def test_large_hash_forces_rehash(self):
        for i in range(0, 5000, 100):
            self.c.send_raw(b"".join(encode("HSET", "big", "f%d" % j, j) for j in range(i, i + 100)))
            for _ in range(100):
                self.c.reply()
        self.assertEqual(self.c.call("HLEN", "big"), 5000)
        for j in range(0, 5000, 97):
            self.assertEqual(self.c.call("HGET", "big", "f%d" % j), str(j).encode())


class ZSetTests(Base):
    def test_basic(self):
        self.assertEqual(self.c.call("ZADD", "z", 3, "c", 1, "a", 2, "b"), 3)
        self.assertEqual(self.c.call("ZADD", "z", 5, "a"), 0)
        self.assertEqual(self.c.call("ZADD", "z", "CH", 6, "a", 7, "d"), 2)
        self.assertEqual(self.c.call("ZADD", "z", "NX", 100, "a"), 0)
        self.assertEqual(self.c.call("ZADD", "z", "XX", 100, "zzz"), 0)
        self.assertEqual(self.c.call("ZCARD", "z"), 4)
        self.assertEqual(self.c.call("ZSCORE", "z", "a"), b"6")
        self.assertIsNone(self.c.call("ZSCORE", "z", "nope"))
        self.assertEqual(self.c.call("ZRANGE", "z", 0, -1), [b"b", b"c", b"a", b"d"])
        self.assertEqual(self.c.call("ZREVRANGE", "z", 0, 1), [b"d", b"a"])
        self.assertEqual(self.c.call("ZRANGE", "z", 0, 1, "WITHSCORES"), [b"b", b"2", b"c", b"3"])
        self.assertEqual(self.c.call("ZRANK", "z", "b"), 0)
        self.assertEqual(self.c.call("ZREVRANK", "z", "b"), 3)
        self.assertIsNone(self.c.call("ZRANK", "z", "nope"))
        self.assertEqual(self.c.call("ZINCRBY", "z", "1.5", "b"), b"3.5")
        self.assertEqual(self.c.call("ZRANGEBYSCORE", "z", "(3", 6), [b"b", b"a"])
        self.assertEqual(self.c.call("ZRANGEBYSCORE", "z", "-inf", "+inf", "LIMIT", 1, 2),
                         [b"b", b"a"])
        self.assertEqual(self.c.call("ZCOUNT", "z", 3, 6), 3)
        self.assertEqual(self.c.call("ZREM", "z", "a", "nope"), 1)
        self.assertTrue(is_err(self.c.call("ZADD", "z", "abc", "m"), "ERR value is not a valid float"))
        self.assertTrue(is_err(self.c.call("ZADD", "z", "NX", "XX", 1, "m"), "ERR XX and NX"))
        self.assertEqual(self.c.call("ZREM", "z", "b", "c", "d"), 3)
        self.assertEqual(self.c.call("EXISTS", "z"), 0)

    def test_same_score_orders_by_member(self):
        self.c.call("ZADD", "z", 1, "b", 1, "a", 1, "c")
        self.assertEqual(self.c.call("ZRANGE", "z", 0, -1), [b"a", b"b", b"c"])

    def test_randomised_against_model(self):
        rnd = random.Random(1234)
        model = {}
        members = ["m%d" % i for i in range(300)]
        for step in range(1500):
            op = rnd.random()
            m = rnd.choice(members)
            if op < 0.55:
                sc = rnd.randint(-50, 50) / 2.0
                self.c.call("ZADD", "z", repr(sc), m)
                model[m] = sc
            elif op < 0.80:
                self.c.call("ZREM", "z", m)
                model.pop(m, None)
            else:
                inc = rnd.randint(-5, 5)
                self.c.call("ZINCRBY", "z", inc, m)
                model[m] = model.get(m, 0.0) + inc
        ordered = sorted(model.items(), key=lambda kv: (kv[1], kv[0].encode()))
        flat = self.c.call("ZRANGE", "z", 0, -1, "WITHSCORES")
        got = [(flat[i].decode(), float(flat[i + 1])) for i in range(0, len(flat), 2)]
        self.assertEqual(got, ordered)
        self.assertEqual(self.c.call("ZCARD", "z"), len(model))
        for idx, (m, _) in enumerate(ordered):
            self.assertEqual(self.c.call("ZRANK", "z", m), idx)
            self.assertEqual(self.c.call("ZREVRANK", "z", m), len(ordered) - 1 - idx)
        for _ in range(40):
            lo, hi = sorted((rnd.randint(-30, 30) / 2.0, rnd.randint(-30, 30) / 2.0))
            want = [m for m, s in ordered if lo <= s <= hi]
            self.assertEqual([x.decode() for x in self.c.call("ZRANGEBYSCORE", "z", repr(lo), repr(hi))], want)
            self.assertEqual(self.c.call("ZCOUNT", "z", repr(lo), repr(hi)), len(want))
        a = rnd.randint(0, len(ordered) - 1)
        b = rnd.randint(a, len(ordered) - 1)
        self.assertEqual([x.decode() for x in self.c.call("ZRANGE", "z", a, b)],
                         [m for m, _ in ordered[a:b + 1]])
        self.assertEqual([x.decode() for x in self.c.call("ZREVRANGE", "z", a, b)],
                         [m for m, _ in reversed(ordered)][a:b + 1])


class ProtocolTests(Base):
    def test_pipelining_keeps_order(self):
        n = 5000
        payload = b"".join(encode("SET", "k%d" % i, i) + encode("GET", "k%d" % i) for i in range(n))
        self.c.send_raw(payload)
        for i in range(n):
            self.assertEqual(self.c.reply(), "OK")
            self.assertEqual(self.c.reply(), str(i).encode())

    def test_empty_request_frames_do_not_stall_deferred_input(self):
        other = self.srv.client()
        try:
            self.c.sock.settimeout(5)
            self.c.send_raw(b"\r\n" * 4097 + encode("PING"))
            self.assertEqual(other.call("PING"), "PONG")
            # Empty inline frames have no replies. The trailing PING proves the
            # deferred client is revisited even though its output queue is empty.
            self.assertEqual(self.c.reply(), "PONG")
        finally:
            other.close()

    def test_large_pipeline_resumes_fairly_across_clients(self):
        count = 4097  # exceeds the default per-event command quantum many times
        other = self.srv.client()
        try:
            self.c.send_raw(b"".join(encode("PING", i) for i in range(count)))
            # A second client must receive service before the first pipeline drains.
            self.assertEqual(other.call("PING"), "PONG")
            for i in range(count):
                self.assertEqual(self.c.reply(), str(i).encode())
            info = self.c.call("INFO", "STATS").decode()
            self.assertRegex(info, r"event_loop_input_yields:[1-9][0-9]*")
            self.assertRegex(info, r"event_loop_deferred_clients:[0-9]+")
            self.assertRegex(info, r"max_commands_per_event:128")
        finally:
            other.close()

    def test_byte_by_byte_delivery(self):
        data = encode("SET", "slow", "value") + encode("GET", "slow")
        for i in range(len(data)):
            self.c.send_raw(data[i:i + 1])
            if i % 7 == 0:
                time.sleep(0.002)
        self.assertEqual(self.c.reply(), "OK")
        self.assertEqual(self.c.reply(), b"value")

    def test_large_values(self):
        blob = os.urandom(5 * 1024 * 1024)
        ok(self, self.c.call("SET", "blob", blob))
        self.assertEqual(self.c.call("GET", "blob"), blob)
        self.assertEqual(self.c.call("STRLEN", "blob"), len(blob))

    def test_many_arguments(self):
        n = 30000
        args = []
        for i in range(n):
            args += ["key%d" % i, "v%d" % i]
        ok(self, self.c.call("MSET", *args))
        self.assertEqual(self.c.call("DBSIZE"), n)
        self.assertEqual(self.c.call("GET", "key%d" % (n - 1)), b"v%d" % (n - 1))

    def test_protocol_errors_close_the_connection(self):
        cases = [b"*1\r\n$abc\r\n", b"*abc\r\n", b"*1\r\nfoo\r\n",
                 b"*1\r\n$99999999999\r\n", b"*2000000\r\n", b"*1\r\n$3\r\nabcXY"]
        for bad in cases:
            c = self.srv.client()
            c.send_raw(bad)
            r = c.reply()
            self.assertTrue(is_err(r, "ERR Protocol error"), (bad, r))
            with self.assertRaises((ConnectionError, OSError)):
                c.reply()
            c.close()
        self.assertEqual(self.c.call("PING"), "PONG")  # the server itself is unharmed

    def test_oversized_inline_request(self):
        c = self.srv.client()
        c.send_raw(b"A" * (70 * 1024))
        self.assertTrue(is_err(c.reply(), "ERR Protocol error"))
        c.close()

    def test_quit(self):
        self.assertEqual(self.c.call("QUIT"), "OK")
        with self.assertRaises((ConnectionError, OSError)):
            self.c.reply()


class ConcurrencyTests(Base):
    def test_parallel_clients(self):
        errors = []

        def worker(wid):
            try:
                c = self.srv.client()
                for i in range(100):
                    k = "w%d:%d" % (wid, i)
                    if c.call("SET", k, "%d-%d" % (wid, i)) != "OK":
                        errors.append("set")
                    if c.call("GET", k) != ("%d-%d" % (wid, i)).encode():
                        errors.append("get")
                c.close()
            except Exception as e:  # noqa: BLE001
                errors.append(repr(e))

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(60)]
        [t.start() for t in threads]
        [t.join() for t in threads]
        self.assertEqual(errors, [])
        self.assertEqual(self.c.call("DBSIZE"), 60 * 100)

    def test_connection_churn_and_aborted_clients(self):
        for i in range(300):
            c = self.srv.client()
            if i % 3 == 0:
                c.close()  # connect and vanish
            elif i % 3 == 1:
                c.send_raw(b"*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$100\r\nxx")  # half a command, then drop
                c.close()
            else:
                self.assertEqual(c.call("PING"), "PONG")
                c.close()
        time.sleep(0.2)
        self.assertEqual(self.c.call("PING"), "PONG")
        info = self.c.call("INFO", "clients").decode()
        self.assertIn("connected_clients:1", info)

    def test_slow_reader_does_not_block_others(self):
        blob = b"x" * (128 * 1024)
        ok(self, self.c.call("SET", "big", blob))
        slow = self.srv.client()
        n = 700  # ~90 MB of replies: beyond the server's output backlog limit
        slow.send_raw(encode("GET", "big") * n)
        time.sleep(0.8)  # the server must stop reading from `slow`, not stall
        other = self.srv.client()
        self.assertEqual(other.call("PING"), "PONG")
        self.assertEqual(other.call("GET", "big"), blob)
        other.close()
        for i in range(n):  # now drain; every reply must be intact and in order
            self.assertEqual(slow.reply(), blob)
        self.assertEqual(slow.call("PING"), "PONG")
        slow.close()


class PersistenceTests(Base):
    def fill(self):
        ok(self, self.c.call("SET", "s", b"bin\x00\r\nval"))
        ok(self, self.c.call("SET", "ttl", "x", "EX", 1000))
        ok(self, self.c.call("SET", "dying", "x", "PX", 150))
        self.c.call("RPUSH", "l", "a", "b", "c")
        self.c.call("HSET", "h", "f1", "v1", "f2", "v2")
        self.c.call("ZADD", "z", 1.5, "one", 2.5, "two", -3, "neg")

    def verify(self):
        self.assertEqual(self.c.call("GET", "s"), b"bin\x00\r\nval")
        self.assertTrue(900 < self.c.call("TTL", "ttl") <= 1000)
        self.assertEqual(self.c.call("LRANGE", "l", 0, -1), [b"a", b"b", b"c"])
        flat = self.c.call("HGETALL", "h")
        self.assertEqual(dict(zip(flat[::2], flat[1::2])), {b"f1": b"v1", b"f2": b"v2"})
        self.assertEqual(self.c.call("ZRANGE", "z", 0, -1, "WITHSCORES"),
                         [b"neg", b"-3", b"one", b"1.5", b"two", b"2.5"])
        self.assertEqual(self.c.call("EXISTS", "dying"), 0)  # expired keys are not resurrected

    def test_save_and_reload(self):
        self.fill()
        time.sleep(0.25)
        ok(self, self.c.call("SAVE"))
        self.restart()
        self.verify()

    def test_bgsave_and_reload(self):
        self.fill()
        time.sleep(0.25)
        self.assertEqual(self.c.call("BGSAVE"), "Background saving started")
        deadline = time.time() + 10
        while time.time() < deadline:
            if b"bgsave_in_progress:0" in self.c.call("INFO", "persistence"):
                break
            time.sleep(0.05)
        self.assertGreater(self.c.call("LASTSAVE"), 0)
        self.restart()
        self.verify()

    def test_shutdown_save(self):
        self.restart(extra=["--save", "3600:1"])
        self.fill()
        time.sleep(0.25)
        self.c.close()
        self.assertEqual(self.srv.stop(), 0)  # SIGTERM saves because a rule is configured
        self.assertTrue(self.srv.start())
        self.c = self.srv.client()
        self.verify()

    def test_autosave_rule(self):
        self.restart(extra=["--save", "1:3"])
        for i in range(5):
            self.c.call("SET", "k%d" % i, i)
        deadline = time.time() + 6
        while time.time() < deadline and not os.path.exists(self.srv.dbfile):
            time.sleep(0.1)
        self.assertTrue(os.path.exists(self.srv.dbfile), "autosave did not fire")

    def test_corrupt_snapshot_refuses_to_start(self):
        self.fill()
        ok(self, self.c.call("SAVE"))
        self.c.close()
        self.srv.stop()
        with open(self.srv.dbfile, "r+b") as f:  # flip one payload byte
            f.seek(12)
            b = f.read(1)
            f.seek(12)
            f.write(bytes([b[0] ^ 0xFF]))
        self.srv.port = free_port()
        self.assertFalse(self.srv.start())
        self.assertIn("cannot load", self.srv.log_text())
        self.srv.stop()
        self.c = None


class AuthTests(Base):
    server_args = ["--requirepass", "s3cret"]

    def test_auth_flow(self):
        self.assertTrue(is_err(self.c.call("PING"), "NOAUTH"))
        self.assertTrue(is_err(self.c.call("GET", "k"), "NOAUTH"))
        self.assertTrue(is_err(self.c.call("AUTH", "wrong"), "WRONGPASS"))
        self.assertTrue(is_err(self.c.call("SET", "k", "v"), "NOAUTH"))
        ok(self, self.c.call("AUTH", "s3cret"))
        ok(self, self.c.call("SET", "k", "v"))
        self.assertEqual(self.c.call("GET", "k"), b"v")
        other = self.srv.client()  # authentication is per connection
        self.assertTrue(is_err(other.call("GET", "k"), "NOAUTH"))
        other.close()


class LimitTests(Base):
    server_args = ["--maxclients", "5"]

    def test_maxclients(self):
        # The readiness probe in ServerProc.start() briefly counts as a client, so
        # let the server reap it, then connect one by one (4 + self.c = 5 = the limit).
        time.sleep(0.3)
        self.assertEqual(self.c.call("PING"), "PONG")
        extra = []
        for _ in range(4):
            e = self.srv.client()
            self.assertEqual(e.call("PING"), "PONG")
            extra.append(e)
        over = self.srv.client()
        r = over.reply()
        self.assertTrue(is_err(r, "ERR max number of clients"))
        over.close()
        extra[0].close()
        time.sleep(0.2)
        again = self.srv.client()
        self.assertEqual(again.call("PING"), "PONG")
        again.close()
        for e in extra[1:]:
            e.close()


class ShutdownTests(Base):
    def test_sigterm_with_busy_connections(self):
        idle = [self.srv.client() for _ in range(20)]
        busy = self.srv.client()
        busy.send_raw(encode("PING") * 1000)
        t0 = time.time()
        self.c.close()
        self.assertEqual(self.srv.stop(), 0)
        self.assertLess(time.time() - t0, 3)
        for c in idle + [busy]:
            c.close()
        self.c = None
        self.assertIn("Bye.", self.srv.log_text())


# ---------------------------------------------------------------------------
# one TestCase per (class, backend)
# ---------------------------------------------------------------------------
def _make_suite_classes():
    out = {}
    for name, cls in list(globals().items()):
        if isinstance(cls, type) and issubclass(cls, Base) and cls is not Base:
            for backend in ("epoll", "io_uring"):
                new = type("%s_%s" % (name, backend), (cls,), {"backend": backend})
                out[new.__name__] = new
            del globals()[name]  # keep unittest from running the backend-less original
    globals().update(out)


_make_suite_classes()

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default=SERVER)
    ap.add_argument("-k", dest="pattern", default=None)
    args, rest = ap.parse_known_args()
    SERVER = args.server
    argv = [sys.argv[0]] + rest
    if args.pattern:
        argv += ["-k", args.pattern]
    unittest.main(argv=argv, verbosity=1)
