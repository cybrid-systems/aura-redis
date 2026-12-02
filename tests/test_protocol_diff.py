#!/usr/bin/env python3
"""Diff the RESP protocol edge cases between the pure-Aura engine, the native
plane and real Redis.

Every case is a raw byte string sent to each server. The reply (and whether
the server closes the connection) must match Redis exactly.
"""
import argparse
import socket
import sys

CASES = [
    ("inline-ping",            b"PING\r\n"),
    ("inline-ping-lf",         b"PING\n"),
    ("inline-spaces",          b"  PING  \r\n"),
    ("inline-set",             b"SET k v\r\n"),
    ("inline-quoted",          b'SET "k 1" v\r\n'),
    ("inline-escaped-quote",   b'SET k "a\\"b"\r\n'),
    ("blank-line",             b"\r\n"),
    ("empty-multibulk",        b"*0\r\n"),
    ("empty-multibulk-ping",   b"*0\r\n*1\r\n$4\r\nPING\r\n"),
    ("bulk-short-len",         b"*2\r\n$3\r\nGET\r\n$8\r\nbench:key\r\n"),
    ("bulk-short-len-then",    b"*3\r\n$3\r\nSET\r\n$8\r\nbench:key\r\n$3\r\nval\r\n"
                              b"*2\r\n$3\r\nGET\r\n$8\r\nbench:key\r\n"),
    ("bulk-long-len-then",     b"*3\r\n$3\r\nSET\r\n$99\r\nbench:key\r\n$3\r\nval\r\n"
                              b"*2\r\n$3\r\nGET\r\n$8\r\nbench:key\r\n"),
    ("bulk-no-term-then",      b"*3\r\n$3\r\nSET\r\n$3\r\nfooXX$3\r\nval\r\n"
                              b"*2\r\n$3\r\nGET\r\n$8\r\nbench:key\r\n"),
    ("bulk-long-len",          b"*2\r\n$3\r\nGET\r\n$99\r\nbench:key\r\n"),
    ("bulk-no-term",           b"*2\r\n$3\r\nGET\r\n$3\r\nfooXX"),
    ("bulk-not-dollar",        b"*2\r\n$3\r\nGET\r\n#3\r\nfoo\r\n"),
    ("array-not-star",         b"%2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n"),
    ("bad-multibulk-len",      b"*xx\r\n"),
    ("neg-multibulk-len",     b"*-1\r\n"),
    ("bad-integer",            b":abc\r\n"),
    ("bad-bulk-len",           b"$abc\r\n"),
    ("lone-cr",                b"PING\r"),
    ("split-pipeline",         b"*1\r\n$4\r\nPING\r\n*1\r\n$4\r\nPING\r\n"),
    ("bad-then-ping",          b"*xx\r\n*1\r\n$4\r\nPING\r\n"),
    ("inline-unbalanced-quote", b'PING "abc\r\n'),
    ("inline-too-long",        b"PING " + b"x" * 70000 + b"\r\n", 5.0),
    ("nul-in-bulk",            b"*3\r\n$3\r\nSET\r\n$1\r\na\r\n$3\r\nva\x00l\r\n"),
]


def raw(port, payload, timeout=0.35):
    """Send payload, read until the socket closes or the reply settles.

    Redis keeps a connection open after a complete reply, so the reply is
    whatever arrives within a short quiet period.
    """
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    except OSError as e:
        return b"<connect-failed:%s>" % str(e).encode()
    s.settimeout(timeout)
    try:
        s.sendall(payload)
    except OSError as e:
        return b"<send-failed:%s>" % str(e).encode()
    data = b""
    try:
        while True:
            c = s.recv(65536)
            if not c:
                break
            data += c
    except socket.timeout:
        pass
    except OSError:
        pass
    try:
        s.close()
    except OSError:
        pass
    return data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ports", default="7799,7800,7900",
                    help="comma-separated ports to compare, in order")
    args = ap.parse_args()
    ports = [int(x) for x in args.ports.split(",") if x]
    names = ["aura", "native", "redis"][:len(ports)]
    bad = 0
    for case in CASES:
        name, payload = case[0], case[1]
        timeout = case[2] if len(case) > 2 else 0.5
        replies = [raw(p, payload, timeout) for p in ports]
        ok = replies[0] == replies[1] == replies[2]
        if not ok:
            bad += 1
        print("%-22s %s" % (name, "OK " if ok else "DIFF"))
        if not ok:
            for n, r in zip(names, replies):
                print("      %-7s %r" % (n, r[:160]))
    print("%d/%d identical across %s" % (len(CASES) - bad, len(CASES), ",".join(map(str, ports))))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
