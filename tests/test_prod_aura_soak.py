#!/usr/bin/env python3
"""Soak the pure-Aura engine: many clients, many commands, verified replies.

The native plane has tests/test_prod_soak.py; this is the same idea for the
Aura-native engine (AURA_REDIS_ENGINE=aura), which has a different
connection model (a fiber per client) and a different memory profile.

It checks that the replies stay correct under load and reports how much
memory the server holds at the end — the Aura runtime does not reclaim the
memory a fiber allocates (cybrid-systems/aura#5729), so the report is the
number to watch, not a failure.

Usage: python3 tests/test_prod_aura_soak.py [--clients 20] [--ops 200]
"""
from __future__ import annotations

import argparse
import socket
import sys
import time


def read_reply(sock, timeout=10.0):
    """Read one complete RESP reply; returns the raw bytes."""
    sock.settimeout(timeout)
    data = b""
    while True:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            break
        if not chunk:
            break
        data += chunk
        if _complete(data):
            break
    return data


def _complete(data: bytes) -> bool:
    if not data:
        return False
    t = data[:1]
    if t in (b"+", b"-", b":"):
        return data.endswith(b"\r\n")
    if t == b"$":
        head, _, rest = data.partition(b"\r\n")
        n = int(head[1:])
        if n < 0:
            return True
        return len(rest) >= n + 2
    if t == b"*":
        head, _, rest = data.partition(b"\r\n")
        n = int(head[1:])
        if n <= 0:
            return True
        # count the elements
        seen = 0
        while seen < n:
            i = rest.find(b"\r\n")
            if i < 0:
                return False
            kind = rest[:1]
            if kind == b"$":
                h, _, r2 = rest.partition(b"\r\n")
                ln = int(h[1:])
                if ln < 0:
                    rest = r2
                else:
                    if len(r2) < ln + 2:
                        return False
                    rest = r2[ln + 2:]
            elif kind in (b"+", b"-", b":"):
                j = rest.find(b"\r\n")
                if j < 0:
                    return False
                rest = rest[j + 2:]
            else:
                return False
            seen += 1
        return True
    return data.endswith(b"\r\n")


def encode(*args: str) -> bytes:
    out = b"*%d\r\n" % len(args)
    for a in args:
        b = a.encode()
        out += b"$%d\r\n%s\r\n" % (len(b), b)
    return out


def worker(port: int, client: int, ops: int, failures: list) -> None:
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=10)
    except OSError as e:
        failures.append(f"client {client}: connect failed: {e}")
        return
    try:
        for i in range(ops):
            key = f"soak:{client}:{i % 16}"
            val = f"v{client}-{i}"
            sock.sendall(encode("SET", key, val))
            if read_reply(sock) != b"+OK\r\n":
                failures.append(f"client {client}: SET {key} -> {read_reply(sock)!r}")
                return
            sock.sendall(encode("GET", key))
            want = f"${len(val)}\r\n{val}\r\n".encode()
            got = read_reply(sock)
            if got != want:
                failures.append(f"client {client}: GET {key} -> {got!r} want {want!r}")
                return
            sock.sendall(encode("PING"))
            if read_reply(sock) != b"+PONG\r\n":
                failures.append(f"client {client}: PING -> {read_reply(sock)!r}")
                return
        sock.sendall(encode("DEL", *keys_for(client)))
        read_reply(sock)
    except OSError as e:
        failures.append(f"client {client}: {e}")
    finally:
        sock.close()


def keys_for(client: int) -> list[str]:
    return [f"soak:{client}:{i}" for i in range(16)]


def rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return -1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=27991)
    ap.add_argument("--clients", type=int, default=20)
    ap.add_argument("--ops", type=int, default=100)
    args = ap.parse_args()

    import os
    import subprocess

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    env = dict(os.environ)
    env.update({
        "AURA_SANDBOX": "off",
        "AURA_REDIS_PORT": str(args.port),
        "AURA_PATH": env.get("AURA_PATH", os.path.join(root, ".deps/aura/lib")),
    })
    log = open("/tmp/aura-soak.log", "wb")
    proc = subprocess.Popen(
        ["aura", "src/redis/server.aura"], cwd=root, env=env, stdout=log, stderr=log)
    try:
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", args.port), timeout=1).close()
                break
            except OSError:
                time.sleep(0.1)
        else:
            print("the server did not start", file=sys.stderr)
            return 1

        before = rss_kb(proc.pid)
        failures: list = []
        t0 = time.time()
        import threading
        threads = [threading.Thread(target=worker,
                                    args=(args.port, c, args.ops, failures))
                   for c in range(args.clients)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        elapsed = time.time() - t0
        after = rss_kb(proc.pid)
        total = args.clients * args.ops * 3
        print(f"soak: {total} commands from {args.clients} clients in {elapsed:.1f}s "
              f"({total / max(elapsed, 0.001):.0f} cmd/s)")
        print(f"soak: rss {before} kB -> {after} kB "
              f"(the aura runtime does not reclaim a fiber's memory, "
              f"cybrid-systems/aura#5729)")
        if failures:
            for f in failures[:10]:
                print("FAIL", f)
            print(f"soak: {len(failures)} failure(s)")
            return 1
        print("soak: OK")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()


if __name__ == "__main__":
    raise SystemExit(main())
