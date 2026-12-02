#!/usr/bin/env python3
"""Randomised command differential: aura-redis (both engines) vs stock redis.

The fixed sweep in tests/test_command_sweep.py covers the commands the
project knows about. This one sends random argument combinations from the
same surface and compares the replies byte for byte, so a case nobody
thought of still gets checked.

The commands whose reply depends on something outside the keyspace (the
clock, a random pick, the server's own state) are left out.

Usage: python3 tests/test_command_fuzz.py [--rounds 400] [--seed 1]
"""
from __future__ import annotations

import argparse
import os
import random
import socket
import sys

NATIVE_PORT = int(os.environ.get("AURA_REDIS_NATIVE_PORT", "7800"))
AURA_PORT = int(os.environ.get("AURA_REDIS_AURA_PORT", "7799"))
AURA_PORTS = (NATIVE_PORT, AURA_PORT)
REDIS_PORT = int(os.environ.get("AURA_REDIS_REDIS_PORT", "7900"))

# The pure-Aura engine does not implement these yet; the native plane does.
AURA_GAPS = {"ZREMRANGEBYRANK"}

# (command, [argument generators])
#   "k"      a key
#   "k2"     a second key
#   "s"      a string value
#   "n"      a number
#   "f"      a float
#   "neg"    a negative number
#   "big"    a large number
#   "member" a set member
#   "field"  a hash field
#   "list"   a list value
COMMANDS = [
    ("GET", ["k"]),
    ("SET", ["k", "s"]),
    ("SET", ["k", "s", "NX"]),
    ("SET", ["k", "s", "XX"]),
    ("SET", ["k", "s", "EX", "n"]),
    ("SET", ["k", "s", "PX", "n"]),
    ("SET", ["k", "s", "KEEPTTL"]),
    ("SET", ["k", "s", "GET"]),
    ("SETNX", ["k", "s"]),
    ("SETEX", ["k", "n", "s"]),
    ("PSETEX", ["k", "n", "s"]),
    ("GETSET", ["k", "s"]),
    ("GETDEL", ["k"]),
    ("GETEX", ["k"]),
    ("GETEX", ["k", "EX", "n"]),
    ("GETEX", ["k", "PERSIST"]),
    ("GETRANGE", ["k", "n", "neg"]),
    ("GETRANGE", ["k", "neg", "n"]),
    ("SETRANGE", ["k", "n", "s"]),
    ("SUBSTR", ["k", "n", "neg"]),
    ("APPEND", ["k", "s"]),
    ("STRLEN", ["k"]),
    ("INCR", ["k"]),
    ("INCRBY", ["k", "n"]),
    ("INCRBYFLOAT", ["k", "f"]),
    ("DECR", ["k"]),
    ("DECRBY", ["k", "neg"]),
    ("EXISTS", ["k"]),
    ("EXISTS", ["k", "k2"]),
    ("DEL", ["k"]),
    ("DEL", ["k", "k2"]),
    ("UNLINK", ["k"]),
    ("TYPE", ["k"]),
    ("TTL", ["k"]),
    ("PTTL", ["k"]),
    ("EXPIRE", ["k", "n"]),
    ("PEXPIRE", ["k", "n"]),
    ("EXPIRE", ["k", "n", "NX"]),
    ("EXPIRE", ["k", "n", "XX"]),
    ("EXPIRETIME", ["k"]),
    ("PERSIST", ["k"]),
    ("RENAME", ["k", "k2"]),
    ("RENAMENX", ["k", "k2"]),
    ("COPY", ["k", "k2"]),
    ("TOUCH", ["k"]),
    ("MSET", ["k", "s", "k2", "s"]),
    ("MSETNX", ["k", "s", "k2", "s"]),
    ("MGET", ["k", "k2"]),
    ("KEYS", ["s"]),
    ("DBSIZE", []),
    ("FLUSHDB", []),
    ("LPUSH", ["k", "list"]),
    ("RPUSH", ["k", "list"]),
    ("LPUSHX", ["k", "list"]),
    ("RPUSHX", ["k", "list"]),
    ("LPOP", ["k"]),
    ("RPOP", ["k"]),
    ("LPOP", ["k", "n"]),
    ("RPOP", ["k", "n"]),
    ("LLEN", ["k"]),
    ("LINDEX", ["k", "n"]),
    ("LRANGE", ["k", "n", "neg"]),
    ("LREM", ["k", "n", "list"]),
    ("LINSERT", ["k", "BEFORE", "list", "list"]),
    ("LSET", ["k", "n", "list"]),
    ("LPOS", ["k", "list"]),
    ("LTRIM", ["k", "n", "neg"]),
    ("HSET", ["k", "field", "s"]),
    ("HSETNX", ["k", "field", "s"]),
    ("HGET", ["k", "field"]),
    ("HDEL", ["k", "field"]),
    ("HGETALL", ["k"]),
    ("HLEN", ["k"]),
    ("HSTRLEN", ["k", "field"]),
    ("HINCRBY", ["k", "field", "n"]),
    ("HINCRBYFLOAT", ["k", "field", "f"]),
    ("SADD", ["k", "member"]),
    ("SREM", ["k", "member"]),
    ("SISMEMBER", ["k", "member"]),
    ("SCARD", ["k"]),
    ("SMEMBERS", ["k"]),
    ("SPOP", ["k"]),
    ("SMOVE", ["k", "k2", "member"]),
    ("SINTER", ["k", "k2"]),
    ("SUNION", ["k", "k2"]),
    ("SDIFF", ["k", "k2"]),
    ("SINTERSTORE", ["k2", "k", "k2"]),
    ("ZADD", ["k", "n", "member"]),
    ("ZSCORE", ["k", "member"]),
    ("ZREM", ["k", "member"]),
    ("ZCARD", ["k"]),
    ("ZRANGE", ["k", "n", "neg"]),
    ("ZREVRANGE", ["k", "n", "neg"]),
    ("ZRANGEBYSCORE", ["k", "neg", "n"]),
    ("ZCOUNT", ["k", "neg", "n"]),
    ("ZINCRBY", ["k", "n", "member"]),
    ("ZSCAN", ["k", "0"]),
    ("XADD", ["k", "1-1", "field", "s"]),
    ("XLEN", ["k"]),
    ("XRANGE", ["k", "-", "+"]),
    ("XDEL", ["k", "1-1"]),
    ("XTRIM", ["k", "MAXLEN", "n"]),
    ("XACK", ["k", "grp", "1-1"]),
    ("SCAN", ["0"]),
    ("HSCAN", ["k", "0"]),
    ("SSCAN", ["k", "0"]),
    ("SORT", ["k"]),
    ("GET", ["k2"]),
    ("SET", ["k2", "s"]),
    ("HMGET", ["k", "field", "g"]),
    ("HEXISTS", ["k", "field"]),
    ("HSTRLEN", ["k", "field"]),
    ("HSETNX", ["k", "field", "s"]),
    ("HINCRBYFLOAT", ["k", "field", "f"]),
    ("SMISMEMBER", ["k", "member"]),
    ("SINTERSTORE", ["k2", "k"]),
    ("SUNIONSTORE", ["k2", "k"]),
    ("SDIFFSTORE", ["k2", "k"]),
    ("SINTERCARD", ["k", "k2"]),
    ("ZRANGEBYLEX", ["k", "-", "+"]),
    ("ZREVRANGEBYLEX", ["k", "+", "-"]),
    ("ZRANGESTORE", ["k2", "k", "0", "-1"]),
    ("ZREMRANGEBYSCORE", ["k", "neg", "n"]),
    ("ZREMRANGEBYRANK", ["k", "0", "n"]),
    ("EXPIRETIME", ["k"]),
    ("PEXPIRETIME", ["k"]),
    ("COPY", ["k", "k2", "REPLACE"]),
    ("LPOS", ["k", "list", "RANK", "n"]),
    ("LPOS", ["k", "list", "COUNT", "n"]),
    ("LINSERT", ["k", "AFTER", "list", "list"]),
    ("LSET", ["k", "n", "list"]),
    ("LTRIM", ["k", "0", "-1"]),
    ("LMOVE", ["k", "k2", "LEFT", "RIGHT"]),
    ("RPOPLPUSH", ["k", "k2"]),
    ("SORT", ["k", "LIMIT", "0", "n"]),
    ("SORT", ["k", "BY", "nope"]),
    ("GETRANGE", ["k", "0", "-1"]),
    ("SUBSTR", ["k", "0", "-1"]),
    ("INCRBYFLOAT", ["k", "f"]),
    ("MSETNX", ["k", "s", "k2", "s"]),
    ("SETNX", ["k", "s"]),
    ("RENAMENX", ["k", "k2"]),
    ("TYPE", ["k2"]),
    ("TTL", ["k2"]),
    ("PTTL", ["k2"]),
    ("KEYS", ["fz:*"]),
    ("SCAN", ["0", "MATCH", "fz:*"]),
    ("SCAN", ["0", "COUNT", "n"]),
    ("HSCAN", ["k", "0", "MATCH", "f*"]),
    ("SSCAN", ["k", "0", "COUNT", "n"]),
    ("ZSCAN", ["k", "0"]),
    ("XACK", ["k", "grp", "1-1"]),
    ("XTRIM", ["k", "MAXLEN", "n"]),
    ("XDEL", ["k", "1-1"]),
    ("XLEN", ["k"]),
    ("XRANGE", ["k", "-", "+", "COUNT", "n"]),
    ("SETEX", ["k", "n", "s"]),
    ("PSETEX", ["k", "n", "s"]),
    ("GETEX", ["k", "EX", "n"]),
    ("GETEX", ["k", "PERSIST"]),
    ("DEL", ["k", "k2", "nokey3"]),
    ("EXPIRE", ["k", "n", "NX"]),
    ("EXPIRE", ["k", "n", "XX"]),
    ("EXPIRE", ["k", "n", "GT"]),
    ("EXPIRE", ["k", "n", "LT"]),
]


def gen(rng, kind, i):
    if kind == "k":
        return "fz:%d" % (i % 7)
    if kind == "k2":
        return "fz2:%d" % (i % 5)
    if kind == "s":
        return rng.choice(["v", "value", "1", "2.5", "", "x" * 40])
    if kind == "n":
        return str(rng.choice([0, 1, 2, 5, -1, 100]))
    if kind == "neg":
        return str(rng.choice([-1, -2, 0, 1, 3]))
    if kind == "f":
        return rng.choice(["1.5", "2.25", "-0.5", "0", "abc"])
    if kind == "big":
        return str(rng.choice([1000000, 999999999]))
    if kind == "member":
        return rng.choice(["a", "b", "c", "zz"])
    if kind == "field":
        return rng.choice(["f", "g"])
    if kind == "list":
        return rng.choice(["a", "b", "c"])
    return "x"


# The members of a set come back in the order the server keeps them, so
# those replies are compared as sets, not as byte strings.
ORDER_FREE = {"SINTER", "SUNION", "SDIFF", "SINTERSTORE", "SUNIONSTORE",
              "SDIFFSTORE", "SMEMBERS", "HGETALL", "HKEYS", "HVALS"}


def normalize(reply, cmd):
    """Sort the members of a set reply so the order does not matter."""
    if cmd not in ORDER_FREE or not reply.startswith(b"*"):
        return reply
    out = []
    i = reply.find(b"\r\n")
    if i < 0:
        return reply
    i += 2
    while i < len(reply):
        if not reply[i:i + 1] == b"$":
            break
        j = reply.find(b"\r\n", i)
        if j < 0:
            break
        n = int(reply[i + 1:j])
        val = reply[j + 2:j + 2 + n]
        out.append(val)
        i = j + 2 + n + 2
    return b"\x00".join(sorted(out))


def encode(args):
    out = b"*%d\r\n" % len(args)
    for a in args:
        b = a.encode()
        out += b"$%d\r\n%s\r\n" % (len(b), b)
    return out


def call(port, *args):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.settimeout(5)
    try:
        s.sendall(encode(args))
        data = b""
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            data += chunk
            if data.endswith(b"\r\n") or data.endswith(b"\r\n\r\n"):
                break
            # a nested array needs the whole thing
            if data.count(b"\r\n") >= 2 * len(args) + 2:
                break
        return data
    finally:
        s.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=400)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--redis-port", type=int, default=REDIS_PORT)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    ports = list(AURA_PORTS) + [args.redis_port]

    diffs = 0
    for i in range(args.rounds):
        cmd, kinds = COMMANDS[i % len(COMMANDS)]
        call_args = [cmd] + [gen(rng, k, i) for k in kinds]
        replies = {}
        for port in ports:
            # the same starting state on every server, so a difference is the
            # command's own doing and not a leftover from an earlier round
            call(port, "FLUSHALL")
            replies[port] = call(port, *call_args)
        ref = normalize(replies[ports[-1]], cmd)
        for port in ports[:-1]:
            if port == AURA_PORT and cmd in AURA_GAPS:
                continue  # a known gap of the pure-Aura engine
            if normalize(replies[port], cmd) != ref:
                diffs += 1
                print(f"DIFF {call_args} on port {port}")
                print(f"     got : {normalize(replies[port], cmd)!r}")
                print(f"     want: {ref!r}")
                break
        if diffs > 60:
            print("too many differences, stopping")
            break
    print(f"{args.rounds} commands, {diffs} differences")
    return 1 if diffs else 0


if __name__ == "__main__":
    raise SystemExit(main())
