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


def while_forms(lines):
    """Yield (line_index, n_args) for every `while` form in the file.

    Aura's `while` takes (cond body). A third argument is evaluated before
    the loop runs, so the enclosing form sees the pre-loop state — a silent
    evaluation-order trap that a paren count alone does not catch.
    """
    depth = 0
    instr = False
    starts = []
    for i, l in enumerate(lines):
        if re.search(r"\(\s*while\b", l):
            starts.append(i)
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
    for i in starts:
        # the extent of the form
        d = 0
        instr = False
        end = i
        for j in range(i, len(lines)):
            l = lines[j]
            k = 0
            while k < len(l):
                c = l[k]
                if instr:
                    if c == "\\":
                        k += 2
                        continue
                    if c == '"':
                        instr = False
                    k += 1
                    continue
                if c == ";":
                    break
                if c == '"':
                    instr = True
                    k += 1
                    continue
                if c == "(":
                    d += 1
                elif c == ")":
                    d -= 1
                    if d == 0:
                        break
                k += 1
            if d == 0:
                end = j
                break
            end = j
        text = "\n".join(lines[i:end + 1])
        text = "\n".join(re.sub(r";.*", "", x) for x in text.split("\n"))
        inner = text[text.index("(") + 1:]
        d = 0
        args = 0
        k = 0
        instr = False
        while k < len(inner):
            c = inner[k]
            if instr:
                if c == "\\":
                    k += 2
                    continue
                if c == '"':
                    instr = False
                k += 1
                continue
            if c == '"':
                instr = True
                k += 1
                continue
            if c == "(":
                d += 1
            elif c == ")":
                if d == 0:
                    break
                d -= 1
            elif c in " \n" and d == 0:
                if k and inner[k - 1] not in " \n":
                    args += 1
            k += 1
        yield i, args


def clause_extent(lines, d, starts, k):
    """(last_line, expected_depth) for clause k.

    The expected depth is the depth the next clause starts at: a clause that
    ends somewhere else has lost or gained a paren.
    """
    i = starts[k]
    end = starts[k + 1] if k + 1 < len(starts) else len(lines)
    # a top-level clause has to end at depth 0 again
    want = 0
    last = end - 1
    while last > i and not lines[last].strip():
        last -= 1
    return last, want


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    fix = "--fix" in sys.argv
    path = args[0]
    lines = open(path).read().split("\n")
    bad = 0
    for _round in range(40):
        d = depths(lines)
        starts = clause_starts(lines)
        changed = False
        for k, i in enumerate(starts):
            if d[i][0] != 0:
                continue          # a nested define is reported separately
            last, want = clause_extent(lines, d, starts, k)
            if last is None:
                continue
            if d[last][1] != want:
                bad += 1
                print(f"{path}:{i+1}: clause ends at depth {d[last][1]}, expected {want}")
                if fix:
                    m = re.match(r"^(.*?)(\)+)$", lines[last])
                    if m:
                        head, closes = m.groups()
                        need = len(closes) + (want - d[last][1])
                        if need < 0:
                            print("  cannot fix: too many parens")
                        else:
                            lines[last] = head + ")" * need
                            print(f"  fixed line {last+1}: {len(closes)} -> {need} parens")
                            changed = True
                break
        if not changed:
            break
        if fix and changed:
            open(path, "w").write("\n".join(lines))
    d = depths(lines)
    if fix and bad:
        open(path, "w").write("\n".join(lines))
    # a (define ...) that is not at the top level is a definition nested in
    # another form: it parses, but the name is not bound outside it
    nested = 0
    d = depths(lines)
    for i, l in enumerate(lines):
        if l.startswith("(define ") and d[i][0] != 0:
            nested += 1
            print(f"{path}:{i+1}: define at depth {d[i][0]} (nested — the name stays local)")
    for i, args in while_forms(lines):
        if args > 2:
            print(f"{path}:{i+1}: while with {args} arguments — the extra one is "
                  f"evaluated before the loop (Aura's while takes cond and body)")

    final = d[-1][1]
    print(f"{path}: final depth {final}, {bad} unbalanced clause(s), {nested} nested define(s)")
    return 1 if (bad or final != 0 or nested) else 0


if __name__ == "__main__":
    raise SystemExit(main())
