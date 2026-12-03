# aura-redis perf log

## 2026-09-23 12:50:30 CST — tip `5ff7e83` (diff-vs-redis E5 hygiene)

Frozen memtier: **1c×1t**, SET:GET=**1:10**, 32B, key 1..10000 **R:R**, `-n 20000`.  
Dataplane parity only — **not** an adaptive win. See [`diff-vs-redis.md`](diff-vs-redis.md).

| Engine | pipeline | Totals ops/s | vs Redis |
|--------|----------|--------------|----------|
| redis:7-alpine | 1 | 41858.69 | 1.00 |
| aura-redis C EVICT=lru | 1 | 44660.90 | **1.067** |
| redis:7-alpine | 16 | 359977.68 | 1.00 |
| aura-redis C EVICT=lru | 16 | 409810.87 | **1.138** |

---

## 2026-09-23 09:59:12 CST — tip `ce55c70` (bench-vs-redis)

Frozen memtier: **1c×1t**, SET:GET=**1:10**, 32B, key 1..10000 **R:R**.

| Engine | pipeline | Totals ops/s | vs Redis |
|--------|----------|--------------|----------|
| redis:7-alpine | 1 | 40412.37 | 1.00 |
| aura-redis C EVICT=lru | 1 | 42546.85 | **1.053** |
| aura-redis C EVICT=lfu | 1 | 45521.07 | **1.126** |
| aura-redis C EVICT=slru | 1 | 46340.49 | **1.147** |
| redis:7-alpine | 16 | 409165.30 | 1.00 |
| aura-redis C EVICT=lru | 16 | 475963.83 | **1.163** |
| aura-redis C EVICT=lfu | 16 | 303817.47 | **0.743** |
| aura-redis C EVICT=slru | 16 | 422101.22 | **1.032** |

Full dual scoreboard: [`redis-compare.md`](redis-compare.md).

---

## 2026-09-23 09:57:16 CST — tip `abfd3f8` (bench-vs-redis dual scoreboard)

Frozen memtier: **1c×1t**, SET:GET=**1:10**, 32B, key 1..10000 **R:R**, `-n 20000`.  
Redis: `redis:7-alpine`. DENY_PLUGIN=1.

| Engine | pipeline | Totals ops/s | vs Redis |
|--------|----------|--------------|----------|
| redis:7-alpine | 1 | 42739.15 | 1.00 |
| aura-redis C EVICT=lru | 1 | 45527.60 | **1.065** |
| aura-redis C EVICT=lfu | 1 | 46623.20 | **1.091** |
| aura-redis C EVICT=slru | 1 | 45543.04 | **1.066** |
| redis:7-alpine | 16 | 398446.06 | 1.00 |
| aura-redis C EVICT=lru | 16 | 444099.03 | **1.115** |
| aura-redis C EVICT=lfu | 16 | 430061.28 | **1.079** |
| aura-redis C EVICT=slru | 16 | 361925.44 | **0.908** |

**Expanded (lru vs redis):** n=100k p=1 **1.042×**; n=100k p=16 **1.162×**; p=8 **0.950×**; 4c×4t **1.055×**.

Hit-quality headline (Aura `policy_agent`): `phase_marathon` adaptive **100%** / 1956 vs LRU **81.8%** / LFU **36.1%** (+18.2pp / +63.9pp).  
Redis side-by-side (fixed policy): see [`redis-compare.md`](redis-compare.md).

Reproduce: `./scripts/bench-vs-redis.sh` · `python3 scripts/bench_regret.py phase_marathon`.

---

## 2026-09-23 06:55:00 CST (Asia/Shanghai) — tip `b64fd21`

**SHA:** `b64fd2171257eb50cae7fc248b69f196f4b0d7d2` (post P2 TLS)  
**Host:** Linux x86_64, 8 CPUs, Intel Xeon (KVM); Release `aura_redis_server` (OpenSSL TLS linked).

Frozen memtier: **1c×1t**, SET:GET=**1:10**, 32B, key 1..10000 **R:R**, `-n 20000`.  
Redis: `redis:7-alpine` (Docker host net). Adaptive throughput row = Py controller (not Aura story).

| Engine | pipeline | Totals ops/s | vs Redis |
|--------|----------|--------------|----------|
| redis:7-alpine | 1 | 42345.61 | 1.00 |
| aura-redis C EVICT=lru | 1 | 47773.97 | **1.128** |
| aura-redis C EVICT=lfu | 1 | 45254.19 | **1.069** |
| aura-redis C adaptive (Py) | 1 | 46341.78 | **1.094** |
| redis:7-alpine | 16 | 413787.40 | 1.00 |
| aura-redis C EVICT=lru | 16 | 460553.59 | **1.113** |
| aura-redis C EVICT=lfu | 16 | 420203.38 | **1.015** |
| aura-redis C adaptive (Py) | 16 | 456225.19 | **1.103** |

**Expanded (lru vs redis):**

| Variant | redis ops/s | aura-lru ops/s | vs Redis |
|---------|-------------|----------------|----------|
| n=100000 p=1 | 41459.49 | 44615.93 | **1.076** |
| n=100000 p=16 | 391785.05 | 447623.57 | **1.142** |
| n=20000 p=8 | 256383.96 | 287079.97 | **1.120** |
| n=20000 p=1 4c×4t | 151140.16 | 168461.66 | **1.115** |

**Gates:** p=1 lru ratio ≥ **1.077** — cleared (**1.128**). Full matrix + hit-rate: **`docs/perf-eval.md`**.

Hit-quality headline (Aura `policy_agent`, same SHA): `phase_marathon` adaptive **100%** / 1956 vs LRU **81.8%** / LFU **42.9%** (+18.2pp / +57.1pp; regret=0). Industry pack PASS. Mutation: `poison_heal` +100pp; `ttl_wave`/`flash_churn`/`prefix_mix` PASS; `mutation_gain`/`evolve_gain` stretch asserts FAIL (Δ=0 vs frozen).

Reproduce: `./scripts/build-native.sh` then memtier matrix + `python3 scripts/bench_regret.py` / `bench_industry.py`.

---

## Prior: 2026-09-22 21:22:30 CST — tip `d1d1db2` / eval `9a968aa`

Recorded: 2026-09-22 21:22:30 CST (Asia/Shanghai)  
**SHA:** `d1d1db2` (docs refresh after e2e at this tip); full eval table also cited at `9a968aa`.

Frozen memtier: **1c×1t**, SET:GET=**1:10**, 32B, key 1..10000 **R:R**, `-n 20000`.  
Data plane: host `aura_redis_server` (Release). Redis: `redis:7-alpine` (Docker host net).

| Engine | pipeline | Totals ops/s | vs Redis |
|--------|----------|--------------|----------|
| redis:7-alpine | 1 | 42056.57 | 1.00 |
| aura-redis C EVICT=lru | 1 | 45282.37 | **1.077** |
| aura-redis C EVICT=lfu | 1 | 45527.39 | **1.083** |
| aura-redis C adaptive (Py) | 1 | 48245.09 | **1.147** |
| redis:7-alpine | 16 | 377287.30 | 1.00 |
| aura-redis C EVICT=lru | 16 | 511312.80 | **1.355** |
| aura-redis C EVICT=lfu | 16 | 508595.26 | **1.348** |
| aura-redis C adaptive (Py) | 16 | 477760.26 | **1.266** |

**Gates:** p=1 ratio ≥ **1.077** (lru) — cleared (≥0.80 iter4). Full matrix + hit-rate: **`docs/perf-eval.md`**.

Hit-rate headline (same era): LRU **0%** vs adaptive **100%** on `hot_protect` / demo-mvp Phase A; `zipf_hotkey` LRU **0%** vs adaptive **97.6%** (later pin-fix → 100%).

Reproduce: `./scripts/bench-e2e.sh` or `./scripts/memtier-cmp.sh`.

### Dynamic eviction + zipf (2026-09-22 Asia/Shanghai)

Harness: `python3 scripts/bench_dynamic_evict.py --workloads hot_protect,ws_shift,oscillate,zipf_hotkey`.

| workload | lru | lfu | adaptive |
|----------|-----|-----|----------|
| hot_protect | 0.0% | 100% | **100%** |
| ws_shift | 100% | 33.4% | **100%** |
| oscillate | 97.6% | 34.8% | **100%** |
| zipf_hotkey | 0.0% | 100% | **97.6%** |

Demo: `./scripts/demo-mvp.sh` Phase A LRU 0% → adaptive 100%. Industry pack: `python3 scripts/bench_industry.py` PASS.

### Iteration 4 levers (headroom / if regresses)

Already applied in v1 C path: epoll ET, TCP_NODELAY, pipelined parse-many-per-read, buffered writes, binary-safe dict with rehash, static `+OK`/`+PONG`/`$-1`, zero-copy GET reply from entry pointer.

Next if needed: `writev` multi-reply, arena/slab values, dict load-factor tuning, io_uring, multi-thread shard.

### Iteration 8 — layout (2026-09-22 Asia/Shanghai)

Added `flat` / `hot_cold` layouts with quiescent `ar_core_set_layout` migrate. Not a memtier gate change; correctness demo: `tests/test_layout.py` (migrate under concurrent SET/GET; promote/demote counters). Soft hot cap ≈ nkeys/4.

### Iteration 7 stretch — plugin live-reload (2026-09-22 Asia/Shanghai)

`PLUGIN` / `ar_core_load_evict_plugin` swaps eviction `.so` under concurrent SET/GET without closing the listen fd. Evidence: `tests/test_plugin_reload.py` (control socket survives; new clients connect; worker errors=0; `reloads>=4`). Not a memtier gate change.
### Iteration — RESP protocol parity + pure-Aura engine profile (2026-12-03)

**redis-benchmark, 20k SET+GET, 50 clients, loopback** (`redis-benchmark 8.0.2`):

| server | SET rps | GET rps |
|---|---|---|
| redis 8.0.2 (stock) | 250,000 | 363,636 |
| aura-redis native C plane | 384,615 | 384,615 |
| aura-redis pure-Aura engine | 2,100 | 2,525 |

The native plane beats stock redis on both loops. The pure-Aura engine is
~100x behind — the gap is the interpreter, not the protocol.

**Pure-Aura engine profile** (`aura-perf diagnose -- aura perf_harness.aura`,
20 rounds over a pipelined buffer):

```
47.3%  aura::compiler::LockedStringHeap::index_slot_locked
48.2%  (the string-heap mint that precedes it)
```

The string heap dominates the engine's request path.

**Finding: memory allocated inside a spawned fiber is never reclaimed.**

Measured with the pure-Aura server (fiber-per-client), one connection:

| workload | RSS before | RSS after | per request |
|---|---|---|---|
| 20k PING | 56168 kB | 58728 kB | 130 B |
| 5k PING (5k connections) | 58728 kB | 61040 kB | 460 B |

Isolated repro — the same loop in the main fiber is reclaimed, in a
`fiber:spawn` body it is not, and yielding does not help:

| loop runs in | RSS after 300k iterations |
|---|---|
| main fiber | 47.8 MB |
| `fiber:spawn` body | 185 MB |
| `fiber:spawn` body, `fiber:yield` each 1000 | 191 MB |

The memory stays resident after the fiber exits. Every allocation kind leaks
the same way (`string-append` 197 MB, `number->string` 126 MB, `cons` 72 MB).
Filed upstream: <https://github.com/cybrid-systems/aura/issues/5729>.

**Mitigation:** `AURA_REDIS_SYNC=1` (sequential accept->serve, no
`fiber:spawn`) cuts the leak to ~1 kB per connection, at the cost of
serving one client at a time. The fiber mode leaks ~91.7 kB per command
with five concurrent clients (measured on the 2026-12-03 nightly: 5
clients x 1500 PINGs grew the RSS by 671 MB), and ~540 kB per
simultaneously-open connection. The native C plane does not leak.

**Protocol work this iteration:** the pure-Aura engine had no inline-command
support, so redis-benchmark's opening inline `PING` was rejected and every run
died with `ERR empty command`. Both engines now parse requests with Redis's
exact grammar and error text — see `tests/test_protocol_diff.py` (27 cases,
byte-identical to stock redis) and `scripts/run-protocol-diff.sh`.

### Iteration — command parity sweep + the pure-Aura command surface (2026-12-03)

`tests/test_command_sweep.py` replays 92 command cases — the same setup on
every server — against stock redis and compares the raw reply bytes. It
found 18 places where the two aura-redis engines disagreed with each other
and 76 where they differed from redis.

The pure-Aura engine gained the missing commands (strings: GETDEL, GETEX,
SETRANGE, GETRANGE, SUBSTR, INCRBYFLOAT, MSETNX, SET ... KEEPTTL/GET;
lists: LPUSHX, RPUSHX, LPOP/RPOP with a count, LREM, LINSERT, LSET, LPOS,
LMOVE, RPOPLPUSH, LTRIM; expiry: EXPIRE NX|XX|GT|LT, PEXPIRE, PTTL;
hash/zset: HSCAN, ZRANGEBYSCORE; server: TIME, CLIENT SETNAME/GETNAME/ID,
COMMAND COUNT). Where it implements a command it now answers byte for byte
like redis.

`scripts/run-command-sweep.sh` runs the sweep in CI; the gate is that the
native plane answers exactly like redis and that the pure-Aura engine
answers like redis for the commands it implements.

**redis-benchmark after the command work** (20k SET+GET, 50 clients):

| server | SET rps | GET rps |
|---|---|---|
| redis 8.0.2 | 289,855 | 377,358 |
| aura-redis native C plane | 357,142 | 357,142 |
| aura-redis pure-Aura engine | 2,053 | 2,516 |

**Two more runtime findings, both reported upstream:**

- `try` / `catch` (or `guard`) around a blocking `tcp-recv` inside a fiber
  kills the connection: the peer gets a TCP reset, the server sees no error
  and the catch clause never runs. The same handler around pure
  computation is fine. The server therefore keeps blocking I/O outside the
  handler and guards only the parse and the dispatch.
  <https://github.com/cybrid-systems/aura/issues/5730>
- The fiber memory leak (issue #5729 above) also shows up as a hang: an
  error inside a command killed the client fiber without closing the
  socket, so the client waited forever. The server now catches an error in
  the parse or the dispatch and answers with an error instead.

**A negative result worth keeping:** replacing the native `substring` +
`string->number` length parse with an interpreted digit scan made the
engine 3.6x *slower* (300k iterations: 2.2 s vs 7.9 s). In Aura the native
primitives win over an interpreted loop; the way to speed the engine up is
to make fewer calls, not to hand-roll the primitives.

### Iteration — the pure-Aura engine reaches Redis parity (2026-12-03)

The command sweep (`tests/test_command_sweep.py`) compares every reply with
stock redis. The pure-Aura engine now answers **75 of the 75 comparable
cases byte for byte like redis**; the four it does not implement need
features the runtime does not offer (BLPOP and BRPOP need a blocking wait,
DUMP and OBJECT need the RDB encoding).

What the work turned up, all of it silent-wrong-answer rather than a crash:

- `while` takes a condition and a body. A third argument is evaluated
  *before* the loop, so a misplaced paren made SDIFF answer with an empty
  set. Reported upstream:
  <https://github.com/cybrid-systems/aura/issues/5731>
- A definition nested inside another form parses, but its name stays
  local, so the caller sees an unbound variable. The paren checker in
  `scripts/check-aura-parens.py` reports both, and it runs in CI.
- `0` is a truthy value in Aura, so `(not (store-list-len ...))` is false
  for an empty list.
- A parameter cannot be `set!` — the database index has to live in a
  `let`.

**The memory leak in a fiber is worse with concurrency.** Soaking the
engine (`tests/test_prod_aura_soak.py`, every reply verified):

| clients | commands | RSS growth |
|---|---|---|
| 1 | 3,000 | +2.7 MB |
| 2 | 600 | +5 MB |
| 5 | 1,500 | +149 MB |
| 20 | 6,000 | +564 MB |

One client leaks 0.9 kB per command, five or more concurrent fibers leak
about 95 kB per command: with more than one client the fibers hand the
worker back and forth, and the growth follows the fiber switches rather
than the work. Written up on
<https://github.com/cybrid-systems/aura/issues/5729>.

**Benchmark after the parity work** (20k SET+GET, 50 clients):

| server | SET rps | GET rps |
|---|---|---|
| redis 8.0.2 | 289,855 | 377,358 |
| aura-redis native C plane | 357,142 | 357,142 |
| aura-redis pure-Aura engine | 2,053 | 2,516 |

The pure-Aura engine is the showcase path, not the production path: the
C plane is 170x faster and does not leak. The engine's remaining gap is
the interpreter — the profile puts almost half of its time in the
runtime's locked string heap (see the comment on #5729).

### Iteration — the native plane reaches command parity (2026-12-03)

The command sweep found 26 of the 92 cases unanswered by the native plane.
They are in now: GETDEL, GETEX, GETRANGE, SUBSTR, MSETNX, INCRBYFLOAT,
SETRANGE, `SET ... GET`, LPUSHX/RPUSHX, `LPOP`/`RPOP` with a count,
LINSERT, LSET, LPOS, LMOVE, RPOPLPUSH, HSETNX, HSTRLEN, HINCRBYFLOAT, SMOVE,
SINTERSTORE, ZINCRBY, ZREVRANGE, ZCOUNT, ZRANGEBYLEX, ZREMRANGEBYSCORE,
ZRANGESTORE, XDEL, XACK, XTRIM, `EXPIRE` with `NX`/`XX`/`GT`/`LT`,
EXPIRETIME, PEXPIRETIME, COPY, TOUCH, RANDOMKEY, SORT, `CLIENT GETNAME`,
RESET and OBJECT.

Three of them had bugs of their own:

- **HSCAN** counted buckets, not fields, so a small hash came back empty on
  the first call and the client had to walk the cursor to see the data.
  Redis' COUNT is a number of fields.
- **GETDEL** read the value and then deleted the entry, so the reply was
  whatever the freed memory held — a use-after-free on the hot path.
- **SORT**'s insertion sort overwrote the element it was moving, which
  crashed the server.

**The sweep is clean**: 92 cases, 0 differences against stock redis on both
engines. The three areas the native plane still does not cover are marked
in the sweep as known gaps: `DUMP` (the RDB value encoding), `BLPOP`/`BRPOP`
(a blocking pop needs a deferred reply) and `SELECT`/`SWAPDB` (the plane has
one keyspace; the pure-Aura engine has 16).

**No hot-path regression** — the new dispatch entries sit after the GET/SET
handlers (redis-benchmark, 30k SET+GET, 50 clients):

| server | SET rps | GET rps |
|---|---|---|
| redis 8.0.2 | 303,030 | 365,853 |
| aura-redis native C plane | 375,000 | 384,615 |
