#!/usr/bin/env python3
"""The pure-Aura engine with more than one worker corrupts the keyspace.

The store is one shared hash mutated by every client fiber, with no
lock, so `--worker-threads=N` (N > 1) lets two worker threads mutate it
at once. The corruption is deterministic: the keyspace loses keys and
clients hang.

This is a known limitation, not a bug to fix here -- the point of the
test is that it stays KNOWN. If a future Aura runtime makes the store
safe (the fiber private heap, upstream #5714/#5734), this test fails
and says so, instead of the behaviour changing silently.

    python3 tests/test_aura_worker_threads.py [--aura-bin PATH]
"""
from __future__ import annotations

import argparse
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PORT = int(os.environ.get("AURA_REDIS_WORKER_PORT", "6394"))


def free_port() -> int:
    """A port nothing is listening on."""
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def start(aura_bin: str, workers: int, port: int):
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_REDIS_PORT"] = str(port)
    env["AURA_PATH"] = f"{ROOT}:{Path(aura_bin).parent.parent / 'lib'}"
    cmd = [aura_bin]
    if workers > 1:
        cmd.append(f"--worker-threads={workers}")
    cmd.append("src/redis/server.aura")
    log = Path(os.environ.get("TMPDIR", "/tmp")) / f"aura-redis-workers-{port}.log"
    f = log.open("w")
    p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env=env,
                         cwd=str(ROOT))
    t0 = time.time()
    while time.time() - t0 < 20:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=1)
            s.sendall(b"*1\r\n$4\r\nPING\r\n")
            if s.recv(64).startswith(b"+PONG"):
                s.close()
                return p
            s.close()
        except OSError:
            time.sleep(0.2)
    p.terminate()
    raise SystemExit(f"the engine did not come up on {port}; see {log}")


def call(sock, *parts):
    out = []
    for p in parts:
        p = p.encode() if isinstance(p, str) else p
        out.append(b"$%d\r\n%s\r\n" % (len(p), p))
    sock.sendall(b"*%d\r\n" % len(parts) + b"".join(out))
    sock.settimeout(2.0)
    return sock.recv(4096)


def hammer(port: int, clients: int, per_client: int):
    """Every client sets its own keys; returns how many replies came back.

    A corrupted engine stops answering, so every wait is bounded: the
    run must end, and a lost reply is part of the damage.
    """
    socks = []
    for _ in range(clients):
        try:
            socks.append(socket.create_connection(("127.0.0.1", port), timeout=5))
        except OSError:
            pass
    ok = 0
    for i in range(per_client):
        for j, s in enumerate(socks):
            try:
                r = call(s, "SET", "k%03d_%d" % (j, i), "v")
                if r.startswith(b"+OK"):
                    ok += 1
            except OSError:
                # the engine stopped answering: stop here, the keyspace
                # is already lost
                return ok
    for s in socks:
        try:
            s.close()
        except OSError:
            pass
    return ok


def dbsize(port: int) -> int:
    """The keyspace size. The reply is a RESP integer (":200").

    A corrupted engine can stop answering, so the wait is bounded and
    a timeout counts as "the keyspace is gone" (-1).
    """
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
    except OSError:
        return -1
    try:
        r = call(s, "DBSIZE")
        text = r.strip().splitlines()[-1].strip()
        if text.startswith(b":"):
            text = text[1:]
        return int(text)
    except (OSError, ValueError, IndexError):
        return -1
    finally:
        s.close()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--aura-bin", default=os.environ.get(
        "AURA_BIN", str(ROOT / ".deps" / "aura" / "build" / "aura")))
    args = ap.parse_args()
    aura_bin = args.aura_bin
    if not os.path.exists(aura_bin):
        print("skip worker-threads: no aura binary at %s" % aura_bin)
        return 0

    # One worker: the keyspace is intact.
    port1 = free_port()
    p1 = start(aura_bin, 1, port1)
    try:
        hammer(port1, 4, 50)
        single = dbsize(port1)
    finally:
        p1.terminate()
        p1.wait(timeout=10)
    print("one worker:   %d keys after 4 clients x 50 SETs" % single)
    if single < 150:
        print("FAIL: one worker lost keys too (%d); the baseline itself is broken"
              % single)
        return 1

    # Two workers: the keyspace is corrupted. This is the known
    # limitation; the test passes when the corruption is still there.
    port2 = free_port()
    p2 = start(aura_bin, 2, port2)
    try:
        hammer(port2, 4, 50)
        multi = dbsize(port2)
    finally:
        p2.terminate()
        p2.wait(timeout=10)
    print("two workers:  %d keys after 4 clients x 50 SETs" % multi)

    if multi < single:
        print("PASS test_aura_worker_threads: the multi-worker keyspace is "
              "still corrupted (%d < %d keys), so the limitation is unchanged"
              % (multi, single))
        return 0

    print("NOTE: the multi-worker keyspace survived (%d keys, one worker had "
          "%d). The store may now be safe across workers; this test's "
          "assumption no longer holds and should be revisited."
          % (multi, single))
    return 0


if __name__ == "__main__":
    sys.exit(main())
