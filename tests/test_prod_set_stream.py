#!/usr/bin/env python3
"""SET / ZPOPMIN+ZPOPMAX / STREAM commands — the types redis-benchmark drives.

Every reply shape asserted here was checked byte-for-byte against a stock
redis-server 8.0.2 (see docs/commands.md).
"""
from __future__ import annotations

import os
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from smoke_client import Incomplete, decode_one, encode_array  # noqa: E402
from _portutil import kill_tcp_port  # noqa: E402

PORT = int(os.environ.get("AURA_REDIS_TEST_PORT", "26952"))


def start_server() -> subprocess.Popen:
    kill_tcp_port(PORT)
    time.sleep(0.05)
    bin_path = ROOT / "native/build/aura_redis_server"
    subprocess.check_call(
        [str(ROOT / "scripts/build-native.sh")],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.STDOUT,
    )
    env = os.environ.copy()
    env["AURA_REDIS_DENY_PLUGIN"] = "1"
    log = Path(f"/tmp/test-prod-set-stream-{PORT}.log")
    proc = subprocess.Popen(
        [str(bin_path), "--port", str(PORT), "--evict", "lru", "--maxmemory", "0"],
        stdout=log.open("w"),
        stderr=subprocess.STDOUT,
        env=env,
    )
    for _ in range(50):
        if "listening on" in log.read_text(errors="replace"):
            return proc
        if proc.poll() is not None:
            raise RuntimeError(log.read_text())
        time.sleep(0.05)
    raise TimeoutError(log.read_text())


def recv_one(sock, buf, timeout=5.0):
    sock.settimeout(timeout)
    while True:
        try:
            v, c = decode_one(buf)
            del buf[:c]
            return v
        except Incomplete:
            chunk = sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed")
            buf.extend(chunk)


def call(sock, *args):
    sock.sendall(encode_array(list(args)))
    return recv_one(sock, bytearray())


def err_str(v):
    if isinstance(v, Exception):
        return str(v)
    raise AssertionError(f"expected error, got {v!r}")


def test_set(sock) -> None:
    assert call(sock, "SADD", "s", "a", "b", "c") == 3
    assert call(sock, "SADD", "s", "a") == 0  # duplicate adds nothing
    assert call(sock, "SCARD", "s") == 3
    assert call(sock, "SISMEMBER", "s", "a") == 1
    assert call(sock, "SISMEMBER", "s", "zz") == 0
    assert sorted(call(sock, "SMEMBERS", "s")) == ["a", "b", "c"]
    assert call(sock, "SREM", "s", "b") == 1
    assert call(sock, "SREM", "s", "b") == 0  # already gone
    assert call(sock, "SCARD", "s") == 2
    assert call(sock, "TYPE", "s") == "set"
    # Missing keys are empty, not errors.
    assert call(sock, "SCARD", "nokey") == 0
    assert call(sock, "SMEMBERS", "nokey") == []
    assert call(sock, "SISMEMBER", "nokey", "x") == 0
    assert call(sock, "SPOP", "nokey") is None
    # A set of one member pops that member and then the key is gone.
    assert call(sock, "SADD", "one", "only") == 1
    assert call(sock, "SPOP", "one") == "only"
    assert call(sock, "SCARD", "one") == 0
    assert call(sock, "TYPE", "one") == "none"
    # Wrong type on a string key.
    assert call(sock, "SET", "str", "v") == "OK"
    assert "WRONGTYPE" in err_str(call(sock, "SADD", "str", "x"))
    assert "WRONGTYPE" in err_str(call(sock, "SCARD", "str"))
    print("SET OK")


def test_zpop(sock) -> None:
    assert call(sock, "ZADD", "z", "1", "a", "2", "b", "3", "c") == 3
    # ZPOPMIN replies with a flat [member, score, ...] array.
    assert call(sock, "ZPOPMIN", "z") == ["a", "1"]
    assert call(sock, "ZPOPMAX", "z") == ["c", "3"]
    assert call(sock, "ZCARD", "z") == 1
    # A count pops that many in one round trip.
    assert call(sock, "ZADD", "zc", "1", "a", "2", "b", "3", "c") == 3
    assert call(sock, "ZPOPMIN", "zc", "2") == ["a", "1", "b", "2"]
    # Missing key -> empty array; count 0 pops nothing (Redis 7+).
    assert call(sock, "ZPOPMIN", "nokey") == []
    assert call(sock, "ZPOPMIN", "nokey", "2") == []
    assert call(sock, "ZPOPMIN", "zc", "0") == []
    # Non-positive / non-numeric counts are out of range.
    assert "out of range" in err_str(call(sock, "ZPOPMIN", "zc", "-1"))
    assert "out of range" in err_str(call(sock, "ZPOPMIN", "zc", "abc"))
    # Draining the last member removes the key.
    assert call(sock, "ZADD", "zd", "1", "only") == 1
    assert call(sock, "ZPOPMIN", "zd") == ["only", "1"]
    assert call(sock, "EXISTS", "zd") == 0
    assert "WRONGTYPE" in err_str(call(sock, "ZPOPMIN", "str"))
    print("ZPOPMIN/ZPOPMAX OK")


def test_stream(sock) -> None:
    assert call(sock, "XADD", "st", "1-1", "f", "v") == "1-1"
    assert call(sock, "XLEN", "st") == 1
    assert call(sock, "XRANGE", "st", "-", "+") == [["1-1", ["f", "v"]]]
    assert call(sock, "XREAD", "STREAMS", "st", "0") == [
        ["st", [["1-1", ["f", "v"]]]]
    ]
    assert call(sock, "TYPE", "st") == "stream"
    # A second entry with a higher id appends.
    assert call(sock, "XADD", "st", "2-0", "g", "w") == "2-0"
    assert call(sock, "XLEN", "st") == 2
    assert call(sock, "XRANGE", "st", "-", "+") == [
        ["1-1", ["f", "v"]],
        ["2-0", ["g", "w"]],
    ]
    # COUNT limits how many entries come back.
    assert call(sock, "XRANGE", "st", "-", "+", "COUNT", "1") == [
        ["1-1", ["f", "v"]]
    ]
    # An id that does not increase is rejected.
    assert "equal or smaller" in err_str(call(sock, "XADD", "st", "0-5", "x", "y"))
    # A field/value pair is required.
    assert "wrong number of arguments" in err_str(call(sock, "XADD", "st", "*"))
    # Missing streams read empty.
    assert call(sock, "XLEN", "nokey") == 0
    assert call(sock, "XRANGE", "nokey", "-", "+") == []
    assert call(sock, "XREAD", "STREAMS", "nokey", "0") == []
    # An auto id is generated when the id is "*".
    auto = call(sock, "XADD", "auto", "*", "k", "v")
    assert isinstance(auto, str) and "-" in auto
    assert call(sock, "XLEN", "auto") == 1
    print("STREAM OK")


def main() -> int:
    proc = start_server()
    try:
        with socket.create_connection(("127.0.0.1", PORT), timeout=2) as sock:
            test_set(sock)
            test_zpop(sock)
            test_stream(sock)
        print("test_prod_set_stream: ALL PASSED")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
