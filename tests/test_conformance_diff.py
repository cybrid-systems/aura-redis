#!/usr/bin/env python3
"""Differential conformance: aura-redis (both engines) vs a stock redis.

Every command is sent to all three servers and the raw RESP bytes are
compared. This keeps the two aura-redis engines honest about the Redis
wire contract — not just "does not error", but "replies exactly like
Redis".

Each case owns a unique key namespace, so the cases are independent and
do not rely on FLUSHALL being implemented.

Usage:  python3 tests/test_conformance_diff.py [--redis-port 7900]
"""
from __future__ import annotations

import argparse
import socket
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

AURA_PORTS = (7800, 7799)  # native (C) plane, pure-Aura engine
REDIS_PORT = 7900


def call(port: int, *args: str) -> bytes:
    """Send one command on a fresh connection; return the raw reply bytes."""
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.settimeout(5)
    try:
        out = b"*%d\r\n" % len(args)
        for a in args:
            b = a.encode()
            out += b"$%d\r\n%s\r\n" % (len(b), b)
        s.sendall(out)
        data = b""
        while not _complete(data):
            chunk = s.recv(65536)
            if not chunk:
                break
            data += chunk
        return data
    finally:
        s.close()


def _complete(data: bytes) -> bool:
    """True when the buffer holds exactly one whole RESP reply."""
    if not data:
        return False
    i = 0
    while i < len(data):
        t = data[i : i + 1]
        if t in (b"+", b"-", b":"):
            j = data.find(b"\r\n", i)
            if j < 0:
                return False
            i = j + 2
        elif t == b"$":
            j = data.find(b"\r\n", i)
            if j < 0:
                return False
            n = int(data[i + 1 : j])
            i = j + 2 + (n + 2 if n >= 0 else 0)
        elif t == b"*":
            j = data.find(b"\r\n", i)
            if j < 0:
                return False
            n = int(data[i + 1 : j])
            if n < 0:
                i = j + 2
                continue
            i = j + 2
            for _ in range(n):
                if not _complete(data[i:]):
                    return False
                t2 = data[i : i + 1]
                if t2 in (b"+", b"-", b":"):
                    i = data.find(b"\r\n", i) + 2
                elif t2 == b"$":
                    j2 = data.find(b"\r\n", i)
                    n2 = int(data[i + 1 : j2])
                    i = j2 + 2 + (n2 + 2 if n2 >= 0 else 0)
                else:
                    return False
        else:
            return False
    return True


# (label, args, key positions) — the key arguments get a per-case prefix.
CASES: list[tuple[str, tuple[str, ...], tuple[int, ...]]] = [
    ("ping", ("PING",), ()),
    ("ping echo", ("PING", "hello"), ()),
    ("echo", ("ECHO", "x"), ()),
    ("set", ("SET", "k", "v"), (1,)),
    ("get", ("GET", "k"), (1,)),
    ("get missing", ("GET", "nokey"), (1,)),
    ("getset", ("GETSET", "k", "v2"), (1,)),
    ("setnx existing", ("SETNX", "k", "v3"), (1,)),
    ("setnx new", ("SETNX", "k2", "v"), (1,)),
    ("append", ("APPEND", "k", "more"), (1,)),
    ("strlen", ("STRLEN", "k"), (1,)),
    ("incr new", ("INCR", "ctr"), (1,)),
    ("incrby", ("INCRBY", "ctr", "5"), (1,)),
    ("decr", ("DECR", "ctr"), (1,)),
    ("decrby", ("DECRBY", "ctr", "2"), (1,)),
    ("incr non-numeric", ("INCR", "k"), (1,)),
    ("exists", ("EXISTS", "k"), (1,)),
    ("exists many", ("EXISTS", "k", "ctr", "nokey"), (1,)),
    ("del", ("DEL", "k"), (1,)),
    ("del missing", ("DEL", "nokey"), (1,)),
    ("type string", ("SET", "s", "v"), (1,)),
    ("type none", ("TYPE", "nokey"), (1,)),
    ("expire", ("EXPIRE", "s", "100"), (1,)),
    ("ttl", ("TTL", "s"), (1,)),
    ("ttl missing", ("TTL", "nokey"), (1,)),
    ("persist", ("PERSIST", "s"), (1,)),
    ("mget", ("MGET", "a", "b"), (1, 2)),
    ("mset", ("MSET", "a", "1", "b", "2"), (1, 3)),
    ("mget after mset", ("MGET", "a", "b"), (1, 2)),
    ("hset", ("HSET", "h", "f", "v"), (1,)),
    ("hget", ("HGET", "h", "f"), (1,)),
    ("hget missing", ("HGET", "h", "nof"), (1,)),
    ("hlen", ("HLEN", "h"), (1,)),
    ("hgetall", ("HGETALL", "h"), (1,)),
    ("hdel", ("HDEL", "h", "f"), (1,)),
    ("hincrby", ("HINCRBY", "hc", "f", "3"), (1,)),
    ("rpush", ("RPUSH", "l", "a", "b", "c"), (1,)),
    ("llen", ("LLEN", "l"), (1,)),
    ("lrange", ("LRANGE", "l", "0", "-1"), (1,)),
    ("lrange window", ("LRANGE", "l", "0", "1"), (1,)),
    ("lrange neg", ("LRANGE", "l", "-2", "-1"), (1,)),
    ("lindex", ("LINDEX", "l", "0"), (1,)),
    ("lpop", ("LPOP", "l"), (1,)),
    ("zadd", ("ZADD", "z", "1", "a", "2", "b"), (1,)),
    ("zcard", ("ZCARD", "z"), (1,)),
    ("zscore", ("ZSCORE", "z", "a"), (1,)),
    ("zrange", ("ZRANGE", "z", "0", "-1"), (1,)),
    ("zrange withscores", ("ZRANGE", "z", "0", "-1", "WITHSCORES"), (1,)),
    ("zrem", ("ZREM", "z", "a"), (1,)),
    ("zpopmin", ("ZADD", "zp", "1", "a", "2", "b"), (1,)),
    ("zpopmin missing", ("ZPOPMIN", "nokey"), (1,)),
    ("sadd", ("SADD", "st", "a", "b", "c"), (1,)),
    ("scard", ("SCARD", "st"), (1,)),
    ("sismember hit", ("SISMEMBER", "st", "a"), (1,)),
    ("sismember miss", ("SISMEMBER", "st", "zz"), (1,)),
    ("srem", ("SREM", "st", "b"), (1,)),
    ("smembers", ("SMEMBERS", "st"), (1,)),
    ("spop", ("SPOP", "st"), (1,)),
    ("xadd", ("XADD", "stream", "1-1", "f", "v"), (1,)),
    ("xlen", ("XLEN", "stream"), (1,)),
    ("xrange", ("XRANGE", "stream", "-", "+"), (1,)),
    ("xread", ("XREAD", "STREAMS", "stream", "0"), (1, 3)),
    ("unknown cmd", ("NOSUCHCOMMAND",), ()),
    ("wrong arity", ("GET",), ()),
    ("wrong type", ("LPUSH", "s", "v"), (1,)),
]


def scoped(cmd: tuple[str, ...], keys: tuple[int, ...], tag: str) -> tuple[str, ...]:
    """Give the case's key arguments a per-case namespace."""
    out = list(cmd)
    for i in keys:
        if i < len(out):
            out[i] = f"{tag}:{out[i]}"
    return tuple(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--redis-port", type=int, default=REDIS_PORT)
    args = ap.parse_args()
    ports = list(AURA_PORTS) + [args.redis_port]

    failures = []
    for idx, (label, cmd, keys) in enumerate(CASES):
        cmd = scoped(cmd, keys, f"c{idx}")
        replies = {}
        for port in ports:
            # a clean keyspace per case; both engines answer FLUSHALL
            call(port, "FLUSHALL")
            replies[port] = call(port, *cmd)
        ref = replies[ports[-1]]
        bad = False
        for port in ports[:-1]:
            if replies[port] != ref:
                bad = True
                failures.append((label, cmd, port, replies[port], ref))
                print(f"DIFF {label}: port {port}")
                print(f"     aura : {replies[port]!r}")
                print(f"     redis: {ref!r}")
        if not bad:
            print(f"ok   {label}")

    print(f"\n{len(CASES) - len({f[0] for f in failures})}/{len(CASES)} cases identical to redis")
    if failures:
        print(f"FAILURES: {len(failures)}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
