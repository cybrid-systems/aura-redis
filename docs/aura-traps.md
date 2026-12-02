# Aura traps this repo hit

Notes on the Aura language and runtime that cost real debugging time in
aura-redis. Each one is a silent wrong answer, not a crash, so they are
worth writing down.

## `while` takes (cond body) — a third argument runs first

```aura
(while (lambda () (> i 0))
  (lambda () (set! out (cons i out)) (set! i (- i 1)))
  (length out))          ; the third argument: evaluated BEFORE the loop
```

The third argument is evaluated before the loop runs, so the enclosing
form reads the pre-loop state. A misplaced closing paren turns into a
silently empty result. `scripts/check-aura-parens.py` counts the arguments
of every `while` and reports the ones with more than two.

Reported upstream: <https://github.com/cybrid-systems/aura/issues/5731>.

## A misplaced paren is only reported at the end of the file

Aura's parser error points at the last line, not at the form that lost its
paren, and a paren that is one too many in one form shows up as a missing
paren somewhere else entirely. The symptom is a form that parses but does
the wrong thing: a `define` nested inside another form keeps its name
local, and a `while` body that closes early changes what the loop does.

`scripts/check-aura-parens.py` walks a file, tracks the nesting depth per
line and compares the depth at the start of every top-level form with the
depth at the end of the previous one. It also reports a `(define ...)`
that is not at the top level, and a `while` with more than two arguments.
It runs in CI over the four files of the pure-Aura engine.

```bash
python3 scripts/check-aura-parens.py src/redis/commands.aura
```

## `0` is a truthy value

`(not 0)` is `#f`, so a zero length or count does not read as "empty" the
way it would in C. Use `(= x 0)` for the check.

## `try` / `catch` around a blocking recv breaks the connection

A handler that spans a blocking `tcp-recv` inside a fiber makes the peer
see a TCP reset; the server side sees no error and the catch clause never
runs. A handler around pure computation is fine. Keep blocking I/O outside
the handler and guard only the pure part — that is what
`src/redis/server.aura` does for the parse and the dispatch.

Reported upstream: <https://github.com/cybrid-systems/aura/issues/5730>.

## Memory allocated inside a spawned fiber is never reclaimed

The same loop in the main fiber is collected; in a `fiber:spawn` body it is
not, and it stays resident after the fiber exits. The pure-Aura server
leaks ~130 bytes per request in the fiber-per-client mode and ~10 in the
sequential mode (`AURA_REDIS_SYNC=1`).

Reported upstream: <https://github.com/cybrid-systems/aura/issues/5729>.

## Native primitives beat interpreted loops

Replacing `substring` + `string->number` (a RESP length parse) with an
interpreted digit scan made the engine 3.6x slower: 300k iterations took
7.9 s instead of 2.2 s. In Aura the way to go faster is to make fewer
calls, not to hand-roll the primitives.

## A parameter cannot be `set!`

`(set! xs ...)` where `xs` is a function parameter is an "unbound
variable: set!" error at runtime. Bind it with a `let` first.
