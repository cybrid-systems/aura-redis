#!/usr/bin/env python3
"""Check (and optionally fix) the paren balance of the top-level clauses of
an Aura file.

The Aura parser reports a missing or an extra paren only at the end of the
file, which makes a misplaced paren hard to find. This walks the file,
tracks the nesting depth per line and compares the depth at the start of
every top-level `(define ...)` clause with the depth at the end of the
previous one: a shift means a clause is unbalanced.

With --fix it rewrites the last line of the offending clause so the depth
matches again.
"""
import re
import sys


def depths(lines):
    """Return (depth_at_line_start, depth_at_line_end) for every line."""
    depth = 0
    instr = False
    out = []
    for l in lines:
        start = depth
        j = 0
        while j < len(l):
            c = l[j]
            if instr:
                if c == "\\":
                    j += 2
                    continue
                if c == '"':
                    instr = False
                j += 1
                continue
            if c == ";":
                break
            if c == '"':
                instr = True
                j += 1
                continue
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
            j += 1
        out.append((start, depth))
    return out


def clause_starts(lines):
    """Line indexes (0-based) of the top-level forms."""
    return [i for i, l in enumerate(lines) if re.match(r"^\(", l)]


def main() -> int:
    path = sys.argv[1]
    fix = "--fix" in sys.argv
    lines = open(path).read().split("\n")
    d = depths(lines)
    starts = clause_starts(lines)
    bad = 0
    for k, i in enumerate(starts):
        end = starts[k + 1] if k + 1 < len(starts) else len(lines)
        want = d[i][0]
        # the clause's last line is the one where the depth returns to want
        last = None
        for j in range(i, end):
            if d[j][1] == want and j > i:
                last = j
                break
        if last is None:
            continue
        if d[last][1] != want:
            bad += 1
            print(f"{path}:{i+1}: clause ends at depth {d[last][1]}, expected {want}")
            if fix:
                # rewrite the trailing parens of the clause's last line
                m = re.match(r"^(.*?)(\)+)$", lines[last])
                if m:
                    head, closes = m.groups()
                    need = len(closes) + (want - d[last][1])
                    if need < 0:
                        print(f"  cannot fix: too many parens")
                    else:
                        lines[last] = head + ")" * need
                        print(f"  fixed line {last+1}: {len(closes)} -> {need} parens")
    if fix and bad:
        open(path, "w").write("\n".join(lines))
    final = depths(lines)[-1][1]
    print(f"{path}: final depth {final}, {bad} unbalanced clause(s)")
    return 1 if (bad or final != 0) else 0


if __name__ == "__main__":
    raise SystemExit(main())
