# aura-redis command contract (C data plane)

**Scope:** `native/src/ar_server.c` dispatch (`aura_redis_server` / FFI serve).  
**Not covered here:** pure-Lisp `AURA_REDIS_ENGINE=aura` (broader demo subset in README).  
**Production product:** string KV cache + Aura control commands — see [`production-plan.md`](production-plan.md).

Last audited: 2026-12-03 for the RESP command-parity work: the strings, lists,
hashes, sets, zsets, streams and key commands that the byte-for-byte sweep
(`tests/test_command_sweep.py`) compares against stock redis.

---

## Command parity: the sweep and the fuzzer

Two tests compare the reply bytes of both engines with stock redis:

- `tests/test_command_sweep.py` — the fixed cases, one command each, with
  the same setup on every server (`scripts/run-command-sweep.sh`).
- `tests/test_command_fuzz.py` — the same surface with random arguments.
  The keyspace is flushed before every round, so a difference is the
  command's own doing and not a leftover from an earlier round. The replies
  of the set commands are compared as sets: the order of the members is the
  server's own business.

The fuzzer found real gaps in both engines, all of them fixed: `SORT` of a
missing key crashed the native plane, `SINTER`/`SUNION`/`SDIFF` were missing
there, the scan commands took any cursor, `SETEX` took a non-positive expire
time, the set and zset commands of the pure-Aura engine answered nil instead
of WRONGTYPE, `LPOS` answered an empty array instead of nil, and `SCAN` was
missing there.

Both tests run in the CI (`scripts/ci-prod.sh` → `scripts/run-command-sweep.sh`).

---

## Supported (implemented)

| Command | Arity | Reply | Notes |
|---------|-------|-------|-------|
| `PING` | 1 or 2 | `+PONG` or bulk | Extra args → wrong-arity error; allowed pre-AUTH |
| `AUTH` | 2 or 3 | `+OK` / WRONGPASS | `AUTH <pass>` or `AUTH <user> <pass>` (user ignored); need `--requirepass` / `AURA_REDIS_REQUIREPASS` |
| `HELLO` | 1+ | array map | Minimal stub; optional `AUTH` inline; allowed pre-AUTH |
| `CONFIG` | GET 3 / SET 4 / REWRITE 2 | array / `+OK` | Knobs: `maxmemory`, `requirepass`, `protected-mode`, `evict-samples`, `bind` (GET), `maxclients`, `timeout`, `tcp-backlog`, `slowlog-log-slower-than`, `dir`, `dbfilename`, `shadow-*`, `hot-*`, `config-file` (GET). Durable SET auto-rewrites `--config` / `AURA_REDIS_CONFIG` file; `CONFIG REWRITE` explicit |
| `CLIENT` | LIST 2 / ID 2 / SETNAME 3 / KILL 3–4 | bulk / int / `+OK` | Ops: `CLIENT LIST` (id/addr/fd/name/age/idle/flags/db/cmd); `CLIENT ID`; `CLIENT SETNAME`; `CLIENT KILL <addr>` or `CLIENT KILL ID <id>` |
| `SLOWLOG` | GET 2–3 / RESET 2 / LEN 2 | array / `+OK` / int | Thin ring (default max 128); threshold `CONFIG slowlog-log-slower-than`; `slowlog-max-len` |
| `SHUTDOWN` | 1–2 | `+OK` then exit | Graceful drain (SIGTERM path alias); NOSAVE/SAVE args ignored (explicit SAVE only) |
| `SAVE` | 1 | `+OK` | P2.13 sync aura-rdb **v2** (string+HASH+LIST+ZSET+TTL) |
| `BGSAVE` | 1 | `+OK` | P2.13 fork child aura-rdb v2 (or sync fallback) |
| `REPLICAOF` / `SLAVEOF` | 3 | `+OK` | P2.14/T2.13: `host port` or `NO ONE`; replica read-only; full-sync string+HASH/LIST/ZSET |
| `SYNC` | 1 | (stream) | P2.14 internal: full sync + feed; not for apps |
| `QUIT` | any | `+OK` then close | Allowed pre-AUTH |
| `RESET` | 1 | `+RESET` | drops the connection state |
| `SORT` | 2 | array | the list's elements: numbers first (numeric order), then the strings |
| `OBJECT` | 2–3 | bulk / error | `ENCODING`; an unknown subcommand is named like redis does |
| `GET` | 2 | bulk / null | |
| `SET` | ≥3 | `+OK` / null bulk / `ERR OOM` | Options: `NX`\|`XX`; `EX`\|`PX`\|`EXAT`\|`PXAT`\|`KEEPTTL` (expire modes mutex); NX/XX fail → null bulk; overwrites typed → string |
| `SETNX` | 3 | integer 0/1 | Alias: set if absent |
| `GETSET` | 3 | bulk / null / WRONGTYPE | Atomically return old string then SET (clears TTL) |
| `EXPIRE` | 3 or 4 | integer 0/1 | `NX`\|`XX`\|`GT`\|`LT` (4 args) |
| `PEXPIRE` | 3 | integer 0/1 | milliseconds |
| `EXPIREAT` | 3 | integer 0/1 | unix seconds absolute |
| `PEXPIREAT` | 3 | integer 0/1 | unix ms absolute |
| `TTL` | 2 | integer | −2 missing, −1 no expire, else seconds |
| `PTTL` | 2 | integer | the same in milliseconds |
| `EXPIRETIME` / `PEXPIRETIME` | 2 | integer | the absolute deadline; −2 missing, −1 no TTL |
| `PEXPIRE` | 3 | integer 0/1 | milliseconds |
| `PTTL` | 2 | integer | −2/−1 / remaining ms |
| `DEL` | ≥2 | integer deleted | multi-key |
| `UNLINK` | ≥2 | integer deleted | Tier-2: DEL-equivalent (single-threaded; no async reclaim) |
| `APPEND` | 3 | integer new length | create if missing; WRONGTYPE on non-string; keeps TTL |
| `STRLEN` | 2 | integer | 0 if missing; WRONGTYPE on non-string |
| `SETEX` | 4 | `+OK` | `SETEX key seconds value` → `ar_set_bin_ex`; seconds ≤0 invalid |
| `PSETEX` | 4 | `+OK` | `PSETEX key milliseconds value` → `ar_set_bin_px` |
| `RENAME` | 3 | `+OK` / ERR | overwrite dest; any type; ERR no such key |
| `RENAMENX` | 3 | integer 0/1 | rename only if dest absent |
| `EXISTS` | ≥2 | integer count | multi-key |
| `MGET` | ≥2 | array of bulks | missing/typed → null bulk per key (not WRONGTYPE) |
| `MSET` | odd ≥3 | `+OK` | key val pairs |
| `MSETNX` | odd ≥3 | integer 0/1 | set every pair only when no key exists |
| `GETDEL` | 2 | bulk / null | the value, then the key is deleted |
| `GETEX` | 2–4 | bulk / null | `EX` seconds\|`PX` millis\|`PERSIST` |
| `GETRANGE` / `SUBSTR` | 4 | bulk | negative indexes; the empty string when out of range |
| `SETRANGE` | 4 | integer | the new length; NUL padding; a negative offset is an error |
| `INCRBYFLOAT` | 3 | bulk | the new value; `ERR value is not a valid float` |
| `COPY` | 3 | integer 0/1 | copy a string value |
| `TOUCH` | ≥2 | integer | the number of keys that exist |
| `RANDOMKEY` | 1 | bulk / null | a key from the store |
| `INCR` / `DECR` | 2 | integer | integer strings only; preserves TTL |
| `INCRBY` / `DECRBY` | 3 | integer | delta; preserves TTL |
| `FLUSHDB` | 1 | `+OK` | |
| `DBSIZE` | 1 | integer | O(N) count of non-expired keys (string+typed); purges expired on walk |
| `COMMAND` | 1 | `*0` | stub for clients that probe |
| `INFO` | 1+ | bulk | Sectioned; flat keys for policy_agent; A7 `keys_{string,hash,list,zset}`/`mem_*`/`bigkey_*`; A9 `hot_soft_cap_*`; A17 `explain_mid`/`explain_reason`/`explain_op`/`explain_evict`/`explain_layout`/`explain`; A19 `unique_sets`. **Stable for agents:** `gets,sets,hits,misses,keys,evict,layout,used_memory,role,connected_slaves,rdb_last_save_time,slowlog_count,keys_string,keys_hash,keys_list,keys_zset` |
| `EVICT` | 1 / 2 / 3 | bulk name / `+OK` | `EVICT` \| `EVICT <noop\|lru\|lfu\|ttl_aware\|slru\|tinylfu>` \| `EVICT samples <n>` |
| `LAYOUT` | 1 / 2 | bulk / `+OK` | `flat` \| `hot_cold` |
| `PIN` | 1 / 2 | list / `+OK` | `PIN` lists; `PIN key` pins |
| `UNPIN` | 2 | integer | |
| `POLICY` | 1/3/2+/7 | bulk/`+OK` | `POLICY` list hints; `POLICY <prefix> <profile>` (M12); **A17** `POLICY EXPLAIN` get/set mid\|reason\|op\|evict\|layout |
| `SHADOW` | 1–3 | bulk / `+OK` | A10: `SHADOW` stats; `SHADOW policy <name>`; `SHADOW sample-pct <n>`; `SHADOW reset\|diverge` |
| `HOTCOLD` | 1 / 3 | bulk / `+OK` | A9: status; `HOTCOLD soft-cap-pct\|soft-cap-min\|promote-on-get <v>` |
| `PLUGIN` | 1 / 2 | bulk / `+OK` | **Denied** when `AURA_REDIS_DENY_PLUGIN=1` |
| `TYPE` | 2 | simple string | `string`/`hash`/`list`/`zset`/`set`/`stream`/`none` (P3.16) |
| `HSET` | ≥4 even | integer | new fields count; multi field/value (P3.16a) |
| `HSETNX` | 4 | integer 0/1 | set the field only when it is missing |
| `HSTRLEN` | 3 | integer | the length of the field's value |
| `HINCRBYFLOAT` | 4 | bulk | the new value; a missing field counts as zero |
| `HGET` | 3 | bulk/null | |
| `HMGET` | ≥3 | array | |
| `HGETALL` | 2 | flat array | field value pairs |
| `HDEL` | ≥3 | integer | |
| `HEXISTS` | 3 | 0/1 | |
| `HLEN` | 2 | integer | |
| `HINCRBY` | 4 | integer | integer field values |
| `HSCAN` | ≥3 | `[cursor, [field, value…]]` | Tier-2: opaque field-bucket cursor; optional `MATCH` (`*`/`?`) + `COUNT` hint; missing key → empty; WRONGTYPE on non-hash |
| `LPUSH` / `RPUSH` | ≥3 | integer length | P3.16b |
| `LPOP` / `RPOP` | 2 or 3 | bulk/null, or an array | with a count: the popped elements; a missing key → a null array |
| `LPUSHX` / `RPUSHX` | 3 | integer | push only when the list exists |
| `LINSERT` | 5 | integer | `BEFORE`\|`AFTER` pivot element; −1 when the pivot is missing |
| `LSET` | 4 | `+OK` / error | `ERR no such key`, `ERR index out of range` |
| `LPOS` | ≥3 | integer / array / null | `RANK`/`COUNT`/`MAXLEN` |
| `LMOVE` | 5 | bulk / null | `LEFT`\|`RIGHT` `LEFT`\|`RIGHT` |
| `RPOPLPUSH` | 3 | bulk / null | the redis 5 spelling of `LMOVE` |
| `LLEN` | 2 | integer | |
| `LRANGE` | 4 | array | Redis index semantics (neg OK) |
| `LINDEX` | 3 | bulk/null | |
| `LREM` | 4 | integer | count>0 head→tail, <0 tail→head, 0=all; empty list deletes key |
| `LTRIM` | 4 | `+OK` | keep [start,stop]; empty → delete key |
| `ZADD` | ≥4 even | integer added | sorted array O(n); hard cap 4096 members |
| `ZINCRBY` | 4 | bulk | the new score |
| `ZREVRANGE` | 4 | array | the members in descending score order |
| `ZCOUNT` | 4 | integer | the members in the score range |
| `ZRANGEBYLEX` | 4 | array | the members in lex order; `-`/`+` are the open ends, the rest in brackets |
| `ZREVRANGEBYLEX` | 4 | array | the members in the other order |
| `ZREMRANGEBYSCORE` | 4 | integer | the members removed |
| `ZREMRANGEBYRANK` | 4 | integer | the members removed, by rank |
| `ZRANGESTORE` | 5 | integer | the members copied into another key |
| `ZSCORE` | 3 | bulk/null | score string |
| `ZREM` | ≥3 | integer | |
| `ZCARD` | 2 | integer | |
| `ZRANGE` | 4–5 | array | optional WITHSCORES |
| `ZRANGEBYSCORE` | ≥4 | array | min/max, -inf/+inf, `(score` exclusive bounds; WITHSCORES; LIMIT; match-cap 256 |
| `ZPOPMIN` / `ZPOPMAX` | 2–3 | flat array | `[member, score, …]`; optional count (0 pops nothing, ≤0 → out of range); pops the key away when the last member goes |
| `SADD` | ≥3 | integer added | new members count; duplicates are no-ops |
| `SMOVE` | 4 | integer 0/1 | move a member between two sets |
| `SINTERSTORE` | ≥3 | integer | the intersection into a new set |
| `SUNIONSTORE` / `SDIFFSTORE` | ≥3 | integer | the union / difference into a new set |
| `SINTERCARD` | ≥3 | integer | how many members the sets have in common (`numkeys` first) |
| `SREM` | ≥3 | integer | removed members count |
| `SMEMBERS` | 2 | array | members in insertion order |
| `SMISMEMBER` | ≥3 | array | 1 for every member that is in the set, 0 for the others |
| `SISMEMBER` | 3 | 0/1 | |
| `SCARD` | 2 | integer | |
| `SPOP` | 2–3 | bulk/null | pops one member (insertion order) or the named one; propagates as `SREM` so replicas stay in step |
| `XADD` | ≥5 odd | bulk id | `<id>` or `*`; `NOMKSTREAM` accepted; `MAXLEN`/`MINID` accepted and ignored (streams are unbounded here) |
| `XDEL` | 3 | integer | the entries removed |
| `XTRIM` | 4 | integer | `MAXLEN n` keeps the last n entries |
| `XACK` | 4 | integer | the engine has no consumer groups, so nothing is acknowledged |
| `XLEN` | 2 | integer | |
| `XRANGE` | 4–6 | array | `[[id, [field, value…]], …]`; optional `COUNT n` |
| `XREAD` | ≥5 | array | `STREAMS key… id…`; `COUNT` honoured; `$` reads nothing yet; `BLOCK` is not supported |
| `MULTI` | 1 | +OK | P3.17a; subsequent cmds → +QUEUED |
| `EXEC` | 1 | array / null array | replies; `*-1` if WATCH key dirty; error if no MULTI |
| `DISCARD` | 1 | +OK | clear queue + watches |
| `WATCH` | ≥2 | +OK | T2.12: mark keys for CAS; not allowed inside MULTI |
| `UNWATCH` | 1 | +OK | clear watched keys / dirty flag |
| `SUBSCRIBE` | ≥2 | array confirms | enters pubsub mode (P3.17b) |
| `UNSUBSCRIBE` | ≥1 | array confirms | no args = all |
| `PUBLISH` | 3 | integer receivers | local subscribers only |
| `SCAN` | ≥2 | `[cursor, [keys…]]` | Tier-2: opaque cursor; optional `MATCH` (`*`/`?`) + `COUNT` hint; string+HASH+LIST+ZSET keys; expires purged on visit |
| `KEYS` | 2 | array | Full keyspace scan via same glob as SCAN; **O(N)** — fine for small Tier-2 caches; prefer SCAN for pagination |



Wrong arity → `-ERR wrong number of arguments for '<cmd>'`.  
Unknown → `-ERR unknown command`.  
Protocol parse failure → `-ERR Protocol error` and connection close.

### RESP parser limits (P0.1)

- Commands are RESP arrays of bulk strings (`*…` + `$…`).
- Inline commands are also accepted, as Redis does: `PING\r\n` → `+PONG`. Words are split on whitespace, `"…"`/`'…'` quote a word, and `\` escapes the next byte. A blank inline line draws no reply; an unbalanced quote is a protocol error; an inline line over 64 KiB is a protocol error.
- Null bulk argv (`$-1`) → protocol error (not a crash).
- Array length `> 64` (`AR_MAX_ARGV`) → protocol error.
- Single bulk length `> 16 MiB` → protocol error; read buffer also capped at 16 MiB.

---

## Unsupported on C data plane (explicit)

These may exist on the Lisp engine or Redis; **not** in `ar_server.c` today:

| Area | Examples |
|------|----------|
| Auth / admin | `MONITOR` (AUTH/HELLO/CLIENT/SLOWLOG/SHUTDOWN done) |
| Persistence / repl | `BGREWRITEAOF`, `PSYNC` (SAVE/BGSAVE/REPLICAOF/SYNC done P2.13–14) |
| Strings extras | `DUMP` (the RDB value encoding) |
| Blocking | `BLPOP` / `BRPOP` — a blocking pop needs a deferred reply, and the plane answers in one pass |
| Databases | `SELECT` / `SWAPDB` — the plane has one keyspace (the pure-Aura engine has 16) |
| Keys extras | `APPEND`/`RENAME`/`RENAMENX`/`UNLINK` done T2.10; `DBSIZE` done T2.11; `KEYS`/`SCAN` done P3.18 |
| (types) | HASH/LIST/ZSET done P3.16 |
| Patterns | `PSUBSCRIBE` (WATCH/UNWATCH done T2.12) |
| Cluster / modules | all |

Clients needing these should not assume Redis parity; extend only under production P3 demand.

---

## Aura control-plane usage

`policy_agent` applies policy via **supported** RESP: `INFO` → `EVICT` / `LAYOUT` / `PIN` / `POLICY`.  
Production profile: `AURA_REDIS_DENY_PLUGIN=1`.


---


## Thin public FFI (Aura `std/ffi`)

In-process typed helpers on `libaura_redis_core.so` (C-string keys; see `ar_core.h`):
`ar_type`, `ar_hset`/`ar_hget`/`ar_hdel`/`ar_hexists`/`ar_hlen`/`ar_hincrby`,
`ar_lpush`/`ar_rpush`/`ar_lpop`/`ar_rpop`/`ar_llen`/`ar_lindex`,
`ar_zadd`/`ar_zscore`/`ar_zrem`/`ar_zcard`. WRONGTYPE → return `-1`/`NULL` and `*wrongtype=1`.
Exercised by `tests/test_types_ffi.aura` — not a substitute for RESP product tests.

## Security (P0.4)

| Knob | Flag | Env | Default |
|------|------|-----|---------|
| Password | `--requirepass <pass>` | `AURA_REDIS_REQUIREPASS` | unset (no AUTH) |
| Bind | `--bind <ip>` | `AURA_REDIS_BIND` | `127.0.0.1` |
| Protected mode | `--protected-mode yes|no` | `AURA_REDIS_PROTECTED_MODE` | `yes` |

- When `requirepass` is set, unauthenticated clients may only run `AUTH` / `PING` / `QUIT` / `HELLO`; others → `-NOAUTH Authentication required.`
- **Protected-mode** (Redis spirit): if enabled **and** no password, non-loopback peers are refused with `-DENIED …` even when `--bind 0.0.0.0`. Loopback always allowed. Password **or** `--protected-mode no` permits remote.
- Default bind remains loopback — safest deploy default; use `--bind 0.0.0.0` + `requirepass` for remote + Aura policy_agent on another host.
- `CONFIG SET/GET` runtime knobs: maxmemory, requirepass, protected-mode, evict-samples, maxclients, timeout, tcp-backlog, dir, dbfilename, …
- **CONFIG persist:** when `--config <path>` or `AURA_REDIS_CONFIG` is set, durable `CONFIG SET` auto-writes that file; `CONFIG REWRITE` rewrites explicitly. Load on boot (defaults → file → CLI/env; CLI wins). Empty path / unset = no file (runtime-only). Default is **disabled** (empty) so casual runs do not drop `aura-redis.conf` in cwd. `requirepass` is stored in cleartext in the file — protect the path.


## A17–A19 short-cycle ops surfaces (2026-09-23)

| ID | Surface | Stable fields | Notes |
|----|---------|---------------|-------|
| **A17** | Audit line + heartbeat + `INFO`/`POLICY EXPLAIN` | `mid`, `reason`, `op`, `evict`, `layout`; heartbeat `last_audit_mid`/`last_explain`; INFO `explain_*` | Join native provenance mid (when Aura hash query works) else agent seq; demo scoreboard = mid join quality, not ops/s |
| **A18** | `AURA_REDIS_SHADOW_AUTOPROMOTE=0\|1` (default **0**) | heartbeat `shadow_autopromote*`; logs `shadow-ab autopromote` | Shadow dry-run winner → canary trial → commit/heal; never EVICT to loser |
| **A19** | INFO `unique_sets`; `AURA_REDIS_POISON_DEFENSE` | heartbeat `poison_active`/`poison_trips` | Unique-SET storm → defensive choose (`lru\|flat\|soft`, no pin); S2 variant |
