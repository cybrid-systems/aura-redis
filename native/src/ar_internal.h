#ifndef AURA_REDIS_AR_INTERNAL_H
#define AURA_REDIS_AR_INTERNAL_H

#include "ar_core.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* P3.16 — value type tag (string remains default / 0). */
typedef enum {
  AR_TYPE_STRING = 0,
  AR_TYPE_HASH = 1,
  AR_TYPE_LIST = 2,
  AR_TYPE_ZSET = 3,
  AR_TYPE_SET = 4,
  AR_TYPE_STREAM = 5,
} ArType;

#define AR_TYPE_COUNT 6

typedef struct ArHashField {
  char* field;
  size_t flen;
  char* val;
  size_t vlen;
  struct ArHashField* next;
} ArHashField;

typedef struct ArHash {
  ArHashField** buckets;
  size_t nbuckets;
  size_t nfields;
} ArHash;

typedef struct ArListNode {
  char* val;
  size_t vlen;
  struct ArListNode* prev;
  struct ArListNode* next;
} ArListNode;

typedef struct ArList {
  ArListNode* head;
  ArListNode* tail;
  size_t len;
} ArList;

typedef struct ArZNode {
  char* member;
  size_t mlen;
  double score;
} ArZNode;

typedef struct ArZSet {
  ArZNode* arr; /* sorted by score asc, then member lex — O(n) insert */
  size_t len;
  size_t cap;
} ArZSet;

/* Set: unordered unique members. Bucketed by member hash so membership
 * tests stay O(1) like the hash type; insertion order is kept in a
 * separate list so SMEMBERS/SPOP stay deterministic. */
typedef struct ArSetMember {
  char* val;
  size_t vlen;
  uint64_t hash;
  struct ArSetMember* next; /* bucket chain */
  struct ArSetMember* onext; /* insertion order chain */
} ArSetMember;

typedef struct ArSet {
  ArSetMember** buckets;
  size_t nbuckets;
  size_t nmembers;
  ArSetMember* head; /* insertion order */
  ArSetMember* tail;
} ArSet;

/* STREAM: append-only log of entries, each with an id "<ms>-<seq>" and a
 * list of field/value pairs. Entries keep insertion order; ids increase. */
typedef struct ArStreamField {
  char* name;
  size_t nlen;
  char* val;
  size_t vlen;
  struct ArStreamField* next;
} ArStreamField;

typedef struct ArStreamEntry {
  uint64_t ms;
  uint64_t seq;
  ArStreamField* fields;
  size_t nfields;
  struct ArStreamEntry* next;
} ArStreamEntry;

typedef struct ArStream {
  ArStreamEntry* head;
  ArStreamEntry* tail;
  size_t len;
  uint64_t last_ms;
  uint64_t last_seq;
} ArStream;

/* Short keys live in the entry so GET/SET compare does not chase a second
 * allocation. 24 bytes covers memtier keys and typical short names; longer
 * keys stay on the heap (key_embed=0). */
#define AR_EMBED_KEY 24

typedef struct ArEntry {
  struct ArEntry* next;
  uint64_t hash; /* ar_key_hash(key); 0 only for a zeroed unused entry */
  size_t klen;
  uint8_t type; /* ArType */
  uint8_t key_embed; /* 1 → key bytes are in embed_key, not a malloc */
  uint8_t val_embed; /* reserved; string values stay heap-allocated */
  uint8_t lfu_freq; /* approximate LFU counter (Iteration 5) */
  uint8_t pinned;   /* MVP M4: skip in eviction when set */
  char embed_key[AR_EMBED_KEY];
  char* key; /* embed_key or malloc; never free when key_embed */
  char* val; /* string payload; NULL for non-string */
  size_t vlen;
  void* obj;    /* ArHash* / ArList* / ArZSet* when type != STRING */
  uint64_t last_access;
  uint64_t expire_at; /* 0 = none; else absolute deadline ms (M9) */
} ArEntry;

typedef enum {
  AR_LAYOUT_FLAT = 0,
  AR_LAYOUT_HOT_COLD = 1,
} ArLayoutKind;

#define AR_MAX_CONN 1024
#define AR_RBUF_INIT (64 * 1024)
#define AR_WBUF_INIT (64 * 1024)

#define AR_MULTI_MAX 128
#define AR_MULTI_ARGV 32
#define AR_PUBSUB_MAX 64
#define AR_WATCH_MAX 64
#define AR_SLOWLOG_MAX 128
#define AR_SLOWLOG_ARGV 8
#define AR_SLOWLOG_ARG_LEN 48
#define AR_ZSET_MAX_MEMBERS 4096
#define AR_ZSET_RANGE_MATCH_CAP 256

typedef struct ArQueuedCmd {
  int argc;
  char* args[AR_MULTI_ARGV];
  size_t alens[AR_MULTI_ARGV];
} ArQueuedCmd;

typedef struct ArSlowEntry {
  uint64_t id;
  int64_t unix_ts; /* seconds */
  uint64_t duration_us;
  int argc;
  char args[AR_SLOWLOG_ARGV][AR_SLOWLOG_ARG_LEN];
  size_t alens[AR_SLOWLOG_ARGV];
} ArSlowEntry;

typedef struct ArConn {
  int fd;
  int in_use;
  char* rbuf;
  size_t rlen;
  size_t rcap;
  char* wbuf;
  size_t wlen;
  size_t wcap;
  size_t woff; /* bytes already written from wbuf */
  int should_close;
  int want_write;
  int authenticated; /* P0.4: 1 if AUTH ok or no requirepass */
  uint64_t last_active_ms; /* P1.12: idle timeout clock */
  int is_replica; /* P2.14: master→replica feed connection */
  int is_master_link; /* P2.14: replica's outbound link to master */
  /* P2.15 TLS */
  void* ssl; /* SSL* when AURA_REDIS_HAS_TLS */
  int is_tls;
  int ssl_hs_done;
  /* P3.17a MULTI/EXEC */
  int in_multi;
  int multi_n;
  ArQueuedCmd multi_q[AR_MULTI_MAX];
  /* T2.12 WATCH/UNWATCH (optimistic locking) */
  int watch_n;
  int watch_dirty; /* CLIENT_DIRTY_CAS */
  char* watch_keys[AR_WATCH_MAX];
  size_t watch_klens[AR_WATCH_MAX];
  /* P3.17b Pub/Sub */
  int pubsub_mode;
  int nsubs;
  char* sub_channels[AR_PUBSUB_MAX];
  size_t sub_clens[AR_PUBSUB_MAX];
  /* Ops surface — CLIENT LIST / SETNAME / ID */
  uint64_t client_id;
  char peer_addr[48]; /* "ip:port" */
  char name[64];
  uint64_t ctime_ms;
  char last_cmd[48];
  /* Inline-command scratch: unquoted args are copied here so quoted args
   * with escapes can be unescaped in place. Offsets are recorded while
   * parsing and resolved to pointers after the last grow. */
  char* ibuf;
  size_t ibuf_len;
  size_t ibuf_cap;
  /* The offending byte for a "expected '$', got 'X'" protocol error. */
  char perr[8];
} ArConn;

struct ArCore {
  /* Primary / hot hash (flat = only table; hot_cold = hot tier) */
  ArEntry** buckets;
  size_t nbuckets;
  size_t nkeys; /* total keys across all tiers */

  /* Cold tier (hot_cold only; NULL when flat) */
  ArEntry** cold_buckets;
  size_t cold_nbuckets;
  size_t hot_nkeys;
  size_t cold_nkeys;

  ArLayoutKind layout;
  uint64_t layout_gen; /* bumped on each successful migrate */
  int layout_busy;     /* 1 while migrate runs (quiescent guard) */
  uint64_t promotions; /* cold→hot on GET */
  uint64_t demotions;  /* hot→cold under pressure */
  uint64_t migrates;

  const ArEvictOps* evict;
  int evict_samples; /* MVP M4: approx sample size (default 16) */
  uint64_t ops, gets, sets, hits, misses;
  uint64_t evicted, expired;
  uint64_t pinned_keys; /* count of entries with pinned=1 */
  uint64_t keys_with_ttl; /* keys with expire_at != 0 (M9) */
  uint64_t expire_at_sum; /* sum of expire_at for avg_ttl proxy (M9) */
  uint64_t clock;
  uint64_t maxmemory; /* 0 = unlimited */
  uint64_t used_memory;

  /* A7 — typed pressure: per-type key counts + memory shares + cheap bigkey */
  uint64_t type_nkeys[AR_TYPE_COUNT];  /* string,hash,list,zset,set */
  uint64_t type_bytes[AR_TYPE_COUNT];  /* attributed used_memory share */
  uint64_t bigkey_bytes;   /* max payload seen */
  uint8_t bigkey_type;     /* ArType of bigkey_bytes */

  /* A9 — hot_cold layout knobs (soft-cap demote + promote-on-GET) */
  int hot_soft_cap_pct;    /* 1..100; default 25 (~nkeys/4) */
  int hot_soft_cap_min;    /* floor keys in hot; default 256 */
  int hot_promote_on_get;  /* 1=promote cold→hot on GET; default 1 */

  /* A10 — shadow / A/B sample path (best-effort; does not dual-store) */
  char shadow_policy[32]; /* alternate policy name for agent dual-score */
  int shadow_sample_pct;  /* 0..100; sample GET hit/miss under live champ */
  uint64_t shadow_samples;
  uint64_t shadow_hits;
  uint64_t shadow_misses;
  uint64_t shadow_diverges; /* agent-reported champ≠challenger choices */
  /* A17 — policy explain join (agent-pushed mid|reason|kernel) */
  char explain_mid[32];
  char explain_reason[64];
  char explain_op[32];
  char explain_evict[16];
  char explain_layout[16];
  char explain_join[192];
  /* A19 — unique SET / keyspace growth counters */
  uint64_t unique_sets; /* SETs that created a new key */
  /* Write-path skips: 0 means do not walk AR_MAX_CONN. */
  int nwatchers; /* connections with watch_n > 0 */
  uint64_t repl_slot_scans; /* slots examined by repl_propagate */

  /* network */
  int listen_fd;
  int epfd;
  int tcp_port; /* bound port for INFO */
  char bind_addr[64]; /* e.g. 127.0.0.1 or 0.0.0.0 */
  int protected_mode; /* P0.4: Redis-ish; default 1 */
  char* requirepass; /* P0.4: NULL/empty = no AUTH required */
  int maxclients; /* P1.12: soft cap ≤ AR_MAX_CONN; default 128 */
  int timeout_sec; /* P1.12: idle client timeout seconds; 0=off */
  int tcp_backlog; /* P1.12: listen backlog; default 512 */
  /* P1.10 — command latency / slowlog */
  int slowlog_slower_than_us; /* threshold µs; default 10000 */
  uint64_t slowlog_count; /* commands slower than threshold */
  ArSlowEntry slowlog[AR_SLOWLOG_MAX];
  int slowlog_len; /* entries currently stored */
  int slowlog_head; /* next write slot (ring) */
  uint64_t slowlog_next_id;
  int slowlog_max_len; /* CONFIG slowlog-max-len; default AR_SLOWLOG_MAX */
  uint64_t cmd_lt_1ms, cmd_lt_10ms, cmd_lt_100ms, cmd_ge_100ms;
  uint64_t cmd_latency_sum_us; /* for avg */
  uint64_t cmd_latency_samples;
  ArConn conns[AR_MAX_CONN];
  int nconns;
  int quit;
  int shutting_down; /* P0.5: stop accept; drain then exit */
  void* evict_plugin; /* dlopen handle; NULL if built-in */
  uint64_t plugin_reloads; /* successful ar_core_load_evict_plugin */

  /* M12 — per-prefix policy hints (RESP POLICY → INFO policy_hints) */
  char policy_pfx[4][16];
  char policy_prof[4][32];
  int policy_n;

  /* Ops — durable CONFIG file (aura-redis.conf) */
  char config_path[512]; /* empty = disabled / default applied in create */
  uint64_t next_client_id; /* CLIENT ID allocator; starts at 1 */

  /* P2.13 — aura-rdb snapshot */
  char rdb_dir[256];
  char rdb_filename[128];
  uint64_t rdb_last_save_time; /* unix seconds; 0 = never */
  int rdb_bgsave_pid;          /* >0 while BGSAVE child runs */
  int rdb_loading;
  int rdb_last_bgsave_ok; /* 1 ok / 0 fail */

  /* P2.14 — best-effort single-replica async replication */
  int nreplicas; /* live is_replica connections; 0 skips repl_propagate scan */
  int repl_readonly; /* 1 if this node is a replica */
  char master_host[64];
  int master_port;
  int repl_applying; /* 1 while applying master stream (no re-entry) */

  /* P2.15 — optional native TLS (second listen fd) */
  int tls_listen_fd;
  int tls_port;
  char tls_cert_file[512];
  char tls_key_file[512];
  char tls_ca_file[512];
  void* ssl_ctx; /* SSL_CTX* when built with OpenSSL */
};

/* Ops — CONFIG file persist (ar_config.c) */
int ar_core_set_config_file(ArCore* core, const char* path);
const char* ar_core_config_file(ArCore* core);
int ar_config_load(ArCore* core);    /* 1 ok (missing file ok); 0 parse/apply error */
int ar_config_rewrite(ArCore* core); /* 1 ok; 0 fail / no path */

/* P2.13 RDB (implemented in ar_rdb.c) */
int ar_rdb_build_path(ArCore* core, char* out, size_t outsz);
int ar_rdb_save(ArCore* core);
int ar_rdb_bgsave(ArCore* core); /* 1 started/ok, 0 fail, -1 already in progress */
int ar_rdb_load(ArCore* core);   /* 1 ok (incl missing file), 0 corrupt/error */
void ar_rdb_poll_bgsave(ArCore* core);
/* T2.12 — notify WATCH clients that a key (or all keys) changed */
void ar_watch_touch(ArCore* core, const char* key, size_t klen);
void ar_watch_touch_all(ArCore* core);

void ar_rdb_wait_bgsave(ArCore* core);
int ar_core_set_rdb_dir(ArCore* core, const char* dir);
const char* ar_core_rdb_dir(ArCore* core);
int ar_core_set_rdb_filename(ArCore* core, const char* name);
const char* ar_core_rdb_filename(ArCore* core);

/* dict helpers used by server */
/* tier_out: 0=hot/flat, 1=cold (only meaningful for hot_cold) */
ArEntry* ar_find_entry(ArCore* core, const char* key, size_t klen,
                       size_t* bucket_out);
ArEntry* ar_find_entry_ex(ArCore* core, const char* key, size_t klen,
                          size_t* bucket_out, int* tier_out);
int ar_entry_set(ArCore* core, const char* key, size_t klen, const char* val,
                 size_t vlen);
/* M9: SET with absolute expire_at ms (0 = no TTL). */
int ar_entry_set_ex(ArCore* core, const char* key, size_t klen, const char* val,
                    size_t vlen, uint64_t expire_at);
uint64_t ar_now_ms(void);
void ar_entry_free(ArCore* core, size_t bucket, ArEntry* e);
void ar_entry_free_ex(ArCore* core, size_t bucket, int tier, ArEntry* e);
void ar_rehash_if_needed(ArCore* core);
/* Promote cold→hot on GET hit; may demote if hot soft-full. */
void ar_touch_get(ArCore* core, ArEntry* e, size_t bucket, int tier);


/* P2.15 TLS helpers (ar_tls.c; soft stubs without OpenSSL) */
int ar_tls_available(void);
void ar_tls_free_ctx(ArCore* core);
int ar_tls_setup_ctx(ArCore* core);
int ar_tls_accept_setup(ArCore* core, ArConn* c);
void ar_tls_conn_free(ArConn* c);
int ar_tls_handshake(ArCore* core, ArConn* c); /* 1 done, 0 want-io, -1 fail */
ssize_t ar_tls_read(ArConn* c, void* buf, size_t n, int* want_write);
ssize_t ar_tls_write(ArConn* c, const void* buf, size_t n, int* want_read);


/* P3.16 — typed value helpers (ar_types.c) */
const char* ar_type_name(uint8_t t);
size_t ar_entry_payload_bytes(const ArEntry* e);
void ar_entry_free_obj(ArEntry* e); /* free typed obj; clears type→string empty */
int ar_entry_ensure_type(ArCore* core, ArEntry* e, uint8_t want); /* 0=ok, -1=WRONGTYPE */

/* HASH */
int ar_hash_hset(ArCore* core, const char* key, size_t klen,
                 int nfields, const char** fields, const size_t* flens,
                 const char** vals, const size_t* vlens, int* wrongtype);
char* ar_hash_hget(ArCore* core, const char* key, size_t klen,
                   const char* field, size_t flen, size_t* out_len, int* wrongtype);
int ar_hash_hdel(ArCore* core, const char* key, size_t klen,
                 int nfields, const char** fields, const size_t* flens, int* wrongtype);
int ar_hash_hexists(ArCore* core, const char* key, size_t klen,
                    const char* field, size_t flen, int* wrongtype);
int64_t ar_hash_hlen(ArCore* core, const char* key, size_t klen, int* wrongtype);
int64_t ar_hash_hincrby(ArCore* core, const char* key, size_t klen,
                        const char* field, size_t flen, int64_t incr,
                        int* wrongtype, int* notint);
/* HSCAN — cursor over hash field buckets; flat field/value elems; MATCH star/question glob + COUNT.
 * Missing key → 0 elems, next_cursor 0. WRONGTYPE → *wrongtype=1. Free via ar_hscan_free. */
void ar_hscan_free(char** elems, size_t* elens, size_t n);
size_t ar_hscan(ArCore* core, const char* key, size_t klen, uint64_t cursor,
                const char* pattern, size_t plen, int count, char*** out_elems,
                size_t** out_elens, uint64_t* next_cursor, int* wrongtype);
/* HGETALL / HMGET helpers: callback or fill arrays — see ar_types.c + server */

ArEntry* ar_entry_get_typed(ArCore* core, const char* key, size_t klen,
                            uint8_t want, size_t* bucket_out, int* tier_out,
                            int* wrongtype);
ArEntry* ar_entry_get_or_create(ArCore* core, const char* key, size_t klen,
                                uint8_t type, size_t* bucket_out, int* tier_out,
                                int* wrongtype);

/* LIST */
int64_t ar_list_push(ArCore* core, const char* key, size_t klen, int left,
                     int nvals, const char** vals, const size_t* vlens,
                     int* wrongtype);
char* ar_list_pop(ArCore* core, const char* key, size_t klen, int left,
                  size_t* out_len, int* wrongtype);
int64_t ar_list_llen(ArCore* core, const char* key, size_t klen, int* wrongtype);
char* ar_list_lindex(ArCore* core, const char* key, size_t klen, int64_t index,
                     size_t* out_len, int* wrongtype);
/* LRANGE fills via iterating; exposed struct accessors */
ArList* ar_list_get(ArCore* core, const char* key, size_t klen, int* wrongtype);
/* LREM: remove count occurrences of element; count>0 head→tail, <0 tail→head, 0=all.
 * Returns removed count; -1 WRONGTYPE. */
int64_t ar_list_lrem(ArCore* core, const char* key, size_t klen, int64_t count,
                     const char* elem, size_t elen, int* wrongtype);
/* LTRIM: keep only [start,stop] inclusive (Redis negative indices). 1=ok, -1 WRONGTYPE. */
int ar_list_ltrim(ArCore* core, const char* key, size_t klen, int64_t start,
                  int64_t stop, int* wrongtype);

/* ZSET */
int ar_zset_zadd(ArCore* core, const char* key, size_t klen,
                 int n, const double* scores, const char** members,
                 const size_t* mlens, int* wrongtype);
char* ar_zset_zscore(ArCore* core, const char* key, size_t klen,
                     const char* member, size_t mlen, size_t* out_len,
                     int* wrongtype);
int ar_zset_zrem(ArCore* core, const char* key, size_t klen,
                 int n, const char** members, const size_t* mlens, int* wrongtype);
int64_t ar_zset_zcard(ArCore* core, const char* key, size_t klen, int* wrongtype);
ArZSet* ar_zset_get(ArCore* core, const char* key, size_t klen, int* wrongtype);
int ar_zset_zpop(ArCore* core, const char* key, size_t klen, int count,
                 int from_min, char*** out, size_t** outlens, double** scores,
                 int* wrongtype);

/* SET */
int ar_set_sadd(ArCore* core, const char* key, size_t klen, int n,
                const char** vals, const size_t* vlens, int* wrongtype);
int ar_set_srem(ArCore* core, const char* key, size_t klen, int n,
                const char** vals, const size_t* vlens, int* wrongtype);
int ar_set_sismember(ArCore* core, const char* key, size_t klen,
                     const char* val, size_t vlen, int* wrongtype);
int64_t ar_set_scard(ArCore* core, const char* key, size_t klen, int* wrongtype);
int ar_set_smembers(ArCore* core, const char* key, size_t klen, char*** out,
                    size_t** outlens, int* count, int* wrongtype);
int ar_set_spop(ArCore* core, const char* key, size_t klen, const char* val,
                size_t vlen, char** out, size_t* outlen, int* wrongtype);

/* STREAM */
int ar_stream_parse_id(const char* p, size_t n, uint64_t* ms, uint64_t* seq);
int ar_stream_format_id(uint64_t ms, uint64_t seq, char* buf, size_t cap);
int ar_stream_xadd(ArCore* core, const char* key, size_t klen, int auto_id,
                   uint64_t id_ms, uint64_t id_seq, int nfields,
                   const char** names, const size_t* nlens, const char** vals,
                   const size_t* vlens, char* out_id, size_t out_cap,
                   int* wrongtype);
int64_t ar_stream_xlen(ArCore* core, const char* key, size_t klen,
                       int* wrongtype);
int ar_stream_xrange(ArCore* core, const char* key, size_t klen, uint64_t from_ms,
                     uint64_t from_seq, uint64_t to_ms, uint64_t to_seq,
                     int64_t count, ArStreamEntry*** out, int* wrongtype);

/* shared */
size_t ar_fnv_hash(const char* s, size_t n);
char* ar_xmemdup(const char* s, size_t n);

/* Key hash for the primary table. Short keys (the GET/SET profile) are one
 * multiply; long keys mix 8-byte chunks. Not FNV — field hashes stay FNV. */
static inline size_t ar_key_hash(const char* s, size_t n) {
  const unsigned char* p = (const unsigned char*)s;
  uint64_t h = 0x9E3779B185EBCA87ull ^ ((uint64_t)n * 0xC2B2AE3D27D4EB4Full);
  size_t i = 0;
  while (i + 8 <= n) {
    uint64_t v;
    memcpy(&v, p + i, 8);
    h ^= v;
    h *= 0xC2B2AE3D27D4EB4Full;
    h ^= h >> 33;
    i += 8;
  }
  if (i < n) {
    uint64_t v = 0;
    memcpy(&v, p + i, n - i);
    h ^= v;
    h *= 0x165667B19E3779F9ull;
  }
  h ^= h >> 32;
  return (size_t)h;
}

static inline void ar_entry_release_key(ArEntry* e) {
  if (!e)
    return;
  if (e->key && !e->key_embed)
    free(e->key);
  e->key = NULL;
  e->key_embed = 0;
}

/* Install key bytes. On OOM the previous key is left unchanged and 0 is returned. */
static inline int ar_entry_assign_key(ArEntry* e, const char* key, size_t klen) {
  if (!e)
    return 0;
  if (klen < AR_EMBED_KEY) {
    char tmp[AR_EMBED_KEY];
    if (klen && key)
      memcpy(tmp, key, klen);
    tmp[klen] = '\0';
    ar_entry_release_key(e);
    memcpy(e->embed_key, tmp, klen + 1);
    e->key = e->embed_key;
    e->key_embed = 1;
  } else {
    char* p = (char*)malloc(klen + 1);
    if (!p)
      return 0;
    if (klen && key)
      memcpy(p, key, klen);
    p[klen] = '\0';
    ar_entry_release_key(e);
    e->key = p;
    e->key_embed = 0;
  }
  e->klen = klen;
  e->hash = ar_key_hash(key ? key : "", klen);
  return 1;
}
void ar_mem_add(ArCore* core, size_t n);
void ar_mem_sub(ArCore* core, size_t n);
/* A7 typed pressure accounting */
void ar_type_stats_add_key(ArCore* core, uint8_t type, size_t bytes);
void ar_type_stats_sub_key(ArCore* core, uint8_t type, size_t bytes);
void ar_type_stats_bytes_delta(ArCore* core, uint8_t type, int64_t delta);
void ar_type_stats_note_bigkey(ArCore* core, uint8_t type, size_t payload);
void ar_type_stats_reset(ArCore* core);
void ar_maybe_evict_pub(ArCore* core);

#endif
