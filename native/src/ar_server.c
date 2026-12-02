#include "ar_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>

#define AR_MAX_ARGV 64
#define AR_MAX_EVENTS 64
/* epoll data.ptr sentinels for listen fds (client conns are real ptrs) */
#define AR_EPOLL_LISTEN_PLAIN ((void*)0)
#define AR_EPOLL_LISTEN_TLS ((void*)1)

void ar_net_shutdown(ArCore* core);

static int flush_writes(ArCore* core, ArConn* c);
static void conn_close(ArCore* core, ArConn* c);

static int set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl < 0)
    return -1;
  return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}


static void multi_clear(ArConn* c) {
  if (!c)
    return;
  for (int i = 0; i < c->multi_n; ++i) {
    for (int a = 0; a < c->multi_q[i].argc; ++a) {
      free(c->multi_q[i].args[a]);
      c->multi_q[i].args[a] = NULL;
    }
    c->multi_q[i].argc = 0;
  }
  c->multi_n = 0;
  c->in_multi = 0;
}

static void watch_clear(ArCore* core, ArConn* c) {
  if (!c)
    return;
  if (c->watch_n > 0 && core && core->nwatchers > 0)
    core->nwatchers--;
  for (int i = 0; i < c->watch_n; ++i) {
    free(c->watch_keys[i]);
    c->watch_keys[i] = NULL;
    c->watch_klens[i] = 0;
  }
  c->watch_n = 0;
  c->watch_dirty = 0;
}

static void pubsub_clear(ArConn* c) {
  if (!c)
    return;
  for (int i = 0; i < c->nsubs; ++i) {
    free(c->sub_channels[i]);
    c->sub_channels[i] = NULL;
    c->sub_clens[i] = 0;
  }
  c->nsubs = 0;
  c->pubsub_mode = 0;
}

static void conn_reset(ArCore* core, ArConn* c) {
  if (core && c->is_replica && core->nreplicas > 0)
    core->nreplicas--;
  multi_clear(c);
  watch_clear(core, c);
  pubsub_clear(c);
  c->fd = -1;
  c->in_use = 0;
  c->rlen = 0;
  c->wlen = 0;
  c->woff = 0;
  c->should_close = 0;
  c->want_write = 0;
  c->authenticated = 0;
  c->is_replica = 0;
  c->is_master_link = 0;
  c->ssl = NULL;
  c->is_tls = 0;
  c->ssl_hs_done = 0;
  c->client_id = 0;
  c->peer_addr[0] = '\0';
  c->name[0] = '\0';
  c->ctime_ms = 0;
  c->last_cmd[0] = '\0';
  c->ibuf_len = 0;
}

static ArConn* conn_alloc(ArCore* core, int fd) {
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    ArConn* c = &core->conns[i];
    if (!c->in_use) {
      if (!c->rbuf) {
        c->rcap = AR_RBUF_INIT;
        c->rbuf = (char*)malloc(c->rcap);
      }
      if (!c->wbuf) {
        c->wcap = AR_WBUF_INIT;
        c->wbuf = (char*)malloc(c->wcap);
      }
      if (!c->rbuf || !c->wbuf)
        return NULL;
      conn_reset(core, c);
      c->fd = fd;
      c->in_use = 1;
      c->last_active_ms = ar_now_ms();
      /* No password configured → treat as authenticated. */
      if (!core->requirepass || !core->requirepass[0])
        c->authenticated = 1;
      if (i + 1 > core->nconns)
        core->nconns = i + 1;
      return c;
    }
  }
  return NULL;
}

static void conn_close(ArCore* core, ArConn* c) {
  if (!c->in_use)
    return;
  if (c->ssl)
    ar_tls_conn_free(c);
  if (c->fd >= 0) {
    epoll_ctl(core->epfd, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
  }
  conn_reset(core, c);
}

static int wbuf_reserve(ArConn* c, size_t need) {
  if (c->wlen + need <= c->wcap)
    return 0;
  size_t ncap = c->wcap;
  while (c->wlen + need > ncap)
    ncap *= 2;
  char* p = (char*)realloc(c->wbuf, ncap);
  if (!p)
    return -1;
  c->wbuf = p;
  c->wcap = ncap;
  return 0;
}

static int wbuf_append(ArConn* c, const char* data, size_t n) {
  if (wbuf_reserve(c, n) < 0)
    return -1;
  memcpy(c->wbuf + c->wlen, data, n);
  c->wlen += n;
  return 0;
}


static int reply_err(ArConn* c, const char* s) {
  size_t n = strlen(s);
  if (wbuf_reserve(c, n + 3) < 0)
    return -1;
  c->wbuf[c->wlen++] = '-';
  memcpy(c->wbuf + c->wlen, s, n);
  c->wlen += n;
  c->wbuf[c->wlen++] = '\r';
  c->wbuf[c->wlen++] = '\n';
  return 0;
}

static int reply_int(ArConn* c, int64_t v) {
  char tmp[48];
  int n = snprintf(tmp, sizeof(tmp), ":%lld\r\n", (long long)v);
  return wbuf_append(c, tmp, (size_t)n);
}

static int reply_null_bulk(ArConn* c) {
  return wbuf_append(c, "$-1\r\n", 5);
}

static int reply_null_array(ArConn* c) {
  /* RESP2 null multi-bulk — Redis EXEC abort under WATCH */
  return wbuf_append(c, "*-1\r\n", 5);
}

static int reply_bulk(ArConn* c, const char* data, size_t n) {
  char hdr[32];
  int hn = snprintf(hdr, sizeof(hdr), "$%zu\r\n", n);
  if (wbuf_reserve(c, (size_t)hn + n + 2) < 0)
    return -1;
  memcpy(c->wbuf + c->wlen, hdr, (size_t)hn);
  c->wlen += (size_t)hn;
  if (n)
    memcpy(c->wbuf + c->wlen, data, n);
  c->wlen += n;
  c->wbuf[c->wlen++] = '\r';
  c->wbuf[c->wlen++] = '\n';
  return 0;
}

static int reply_ok(ArConn* c) { return wbuf_append(c, "+OK\r\n", 5); }

static int reply_array_empty(ArConn* c) { return wbuf_append(c, "*0\r\n", 4); }

/* Compare two byte strings lexicographically, like redis's stringCompare. */
static int ar_lex_cmp(const char* a, size_t alen, const char* b, size_t blen) {
  size_t n = alen < blen ? alen : blen;
  if (n) {
    int c = memcmp(a, b, n);
    if (c)
      return c < 0 ? -1 : 1;
  }
  if (alen == blen)
    return 0;
  return alen < blen ? -1 : 1;
}
static int reply_pong(ArConn* c) { return wbuf_append(c, "+PONG\r\n", 7); }

/* RESP simple string (+foo\r\n). Redis uses this for TYPE; a bulk string
 * there is a wire-level difference some clients notice. */
static int reply_simple(ArConn* c, const char* data, size_t n) {
  if (wbuf_reserve(c, n + 3) < 0)
    return -1;
  c->wbuf[c->wlen++] = '+';
  if (n)
    memcpy(c->wbuf + c->wlen, data, n);
  c->wlen += n;
  c->wbuf[c->wlen++] = '\r';
  c->wbuf[c->wlen++] = '\n';
  return 0;
}


static int parse_double(const char* p, size_t n, double* out) {
  if (!p || n == 0 || n >= 64)
    return 0;
  char buf[64];
  memcpy(buf, p, n);
  buf[n] = '\0';
  if (n == 4 && (memcmp(buf, "-inf", 4) == 0 || memcmp(buf, "-Inf", 4) == 0 ||
                 memcmp(buf, "-INF", 4) == 0)) {
    *out = -1.0 / 0.0;
    return 1;
  }
  if ((n == 3 && (memcmp(buf, "inf", 3) == 0 || memcmp(buf, "Inf", 3) == 0 ||
                  memcmp(buf, "INF", 3) == 0)) ||
      (n == 4 && (memcmp(buf, "+inf", 4) == 0 || memcmp(buf, "+Inf", 4) == 0 ||
                  memcmp(buf, "+INF", 4) == 0))) {
    *out = 1.0 / 0.0;
    return 1;
  }
  char* end = NULL;
  *out = strtod(buf, &end);
  return end && end != buf && *end == '\0';
}

/* Redis score bound: an optional leading '(' means the bound is exclusive.
   -inf/+inf are accepted by parse_double. */
static int parse_score_bound(const char* p, size_t n, double* out,
                             int* exclusive) {
  *exclusive = 0;
  if (n > 0 && p[0] == '(') {
    *exclusive = 1;
    p++;
    n--;
  }
  return parse_double(p, n, out);
}

/* A decimal number: the whole string has to be digits, like redis asks.
 * Returns 1 and fills out when the text is a number. */
static int parse_i64(const char* p, size_t len, int64_t* out) {
  if (!p || len == 0 || len >= 32)
    return 0;
  char buf[32];
  memcpy(buf, p, len);
  buf[len] = '\0';
  char* end = NULL;
  errno = 0;
  long long v = strtoll(buf, &end, 10);
  if (errno != 0 || !end || *end != '\0')
    return 0;
  *out = (int64_t)v;
  return 1;
}

static int cmd_eq(const char* a, size_t alen, const char* lit) {
  size_t n = strlen(lit);
  if (alen != n)
    return 0;
  for (size_t i = 0; i < n; ++i) {
    char ca = a[i];
    char cb = lit[i];
    if (ca >= 'A' && ca <= 'Z')
      ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z')
      cb = (char)(cb - 'A' + 'a');
    if (ca != cb)
      return 0;
  }
  return 1;
}

typedef struct {
  const char* p;
  size_t len;
} Arg;

/* --- P2.14 replication (best-effort string KV) --- */
static int resp_append_bulk(ArConn* dst, const char* p, size_t n) {
  char hdr[48];
  int hn = snprintf(hdr, sizeof(hdr), "$%zu\r\n", n);
  if (hn < 0 || wbuf_append(dst, hdr, (size_t)hn) < 0)
    return -1;
  if (n && wbuf_append(dst, p, n) < 0)
    return -1;
  return wbuf_append(dst, "\r\n", 2);
}

static int resp_append_array_hdr(ArConn* dst, int argc) {
  char hdr[32];
  int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc);
  if (hn < 0)
    return -1;
  return wbuf_append(dst, hdr, (size_t)hn);
}

static void repl_arm_flush(ArCore* core, ArConn* r) {
  if (!r || !r->in_use)
    return;
  if (flush_writes(core, r) < 0)
    conn_close(core, r);
}

static void repl_propagate(ArCore* core, Arg* argv, int argc) {
  if (!core || !argv || argc < 1)
    return;
  if (core->repl_readonly || core->repl_applying)
    return;
  /* No replica: do not walk the 1024-slot table. repl_slot_scans stays 0
   * so a test can see the empty scan if this return is removed. */
  if (core->nreplicas <= 0)
    return;
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    core->repl_slot_scans++;
    ArConn* r = &core->conns[i];
    if (!r->in_use || !r->is_replica)
      continue;
    if (resp_append_array_hdr(r, argc) < 0) {
      conn_close(core, r);
      continue;
    }
    int bad = 0;
    for (int a = 0; a < argc; ++a) {
      if (resp_append_bulk(r, argv[a].p, argv[a].len) < 0) {
        bad = 1;
        break;
      }
    }
    if (bad)
      conn_close(core, r);
    else
      repl_arm_flush(core, r);
  }
}

static int repl_emit_expire(ArConn* c, ArEntry* e, uint64_t now) {
  if (!e->expire_at)
    return 0;
  int64_t ttl_sec = (int64_t)((e->expire_at - now + 999) / 1000);
  if (ttl_sec <= 0)
    return 0;
  char ttlbuf[32];
  int tn = snprintf(ttlbuf, sizeof(ttlbuf), "%lld", (long long)ttl_sec);
  if (tn < 0)
    return -1;
  if (resp_append_array_hdr(c, 3) < 0 || resp_append_bulk(c, "EXPIRE", 6) < 0 ||
      resp_append_bulk(c, e->key, e->klen) < 0 ||
      resp_append_bulk(c, ttlbuf, (size_t)tn) < 0)
    return -1;
  return 0;
}

static int repl_sync_string(ArConn* c, ArEntry* e, uint64_t now) {
  int64_t ttl_sec = -1;
  if (e->expire_at) {
    ttl_sec = (int64_t)((e->expire_at - now + 999) / 1000);
    if (ttl_sec <= 0)
      return 0;
  }
  if (ttl_sec > 0) {
    char ttlbuf[32];
    int tn = snprintf(ttlbuf, sizeof(ttlbuf), "%lld", (long long)ttl_sec);
    if (resp_append_array_hdr(c, 5) < 0 || resp_append_bulk(c, "SET", 3) < 0 ||
        resp_append_bulk(c, e->key, e->klen) < 0 ||
        resp_append_bulk(c, e->val, e->vlen) < 0 ||
        resp_append_bulk(c, "EX", 2) < 0 ||
        resp_append_bulk(c, ttlbuf, (size_t)tn) < 0)
      return -1;
  } else {
    if (resp_append_array_hdr(c, 3) < 0 || resp_append_bulk(c, "SET", 3) < 0 ||
        resp_append_bulk(c, e->key, e->klen) < 0 ||
        resp_append_bulk(c, e->val, e->vlen) < 0)
      return -1;
  }
  return 0;
}

static int repl_sync_hash(ArConn* c, ArEntry* e, uint64_t now) {
  ArHash* h = (ArHash*)e->obj;
  if (!h || h->nfields == 0)
    return 0;
  int argc = 2 + (int)h->nfields * 2;
  if (resp_append_array_hdr(c, argc) < 0 || resp_append_bulk(c, "HSET", 4) < 0 ||
      resp_append_bulk(c, e->key, e->klen) < 0)
    return -1;
  for (size_t bi = 0; bi < h->nbuckets; ++bi) {
    for (ArHashField* f = h->buckets[bi]; f; f = f->next) {
      if (resp_append_bulk(c, f->field, f->flen) < 0 ||
          resp_append_bulk(c, f->val, f->vlen) < 0)
        return -1;
    }
  }
  return repl_emit_expire(c, e, now);
}

static int repl_sync_list(ArConn* c, ArEntry* e, uint64_t now) {
  ArList* l = (ArList*)e->obj;
  if (!l || l->len == 0)
    return 0;
  int argc = 2 + (int)l->len;
  if (resp_append_array_hdr(c, argc) < 0 || resp_append_bulk(c, "RPUSH", 5) < 0 ||
      resp_append_bulk(c, e->key, e->klen) < 0)
    return -1;
  for (ArListNode* n = l->head; n; n = n->next) {
    if (resp_append_bulk(c, n->val, n->vlen) < 0)
      return -1;
  }
  return repl_emit_expire(c, e, now);
}

static int repl_sync_zset(ArConn* c, ArEntry* e, uint64_t now) {
  ArZSet* z = (ArZSet*)e->obj;
  if (!z || z->len == 0)
    return 0;
  int argc = 2 + (int)z->len * 2;
  if (resp_append_array_hdr(c, argc) < 0 || resp_append_bulk(c, "ZADD", 4) < 0 ||
      resp_append_bulk(c, e->key, e->klen) < 0)
    return -1;
  for (size_t i = 0; i < z->len; ++i) {
    char sbuf[64];
    int sn = snprintf(sbuf, sizeof(sbuf), "%.17g", z->arr[i].score);
    if (sn < 0 || resp_append_bulk(c, sbuf, (size_t)sn) < 0 ||
        resp_append_bulk(c, z->arr[i].member, z->arr[i].mlen) < 0)
      return -1;
  }
  return repl_emit_expire(c, e, now);
}

/* P2.14+/T2.13 — full sync string + HASH/LIST/ZSET (+ TTL). */
static int repl_sync_set(ArConn* c, ArEntry* e, uint64_t now) {
  ArSet* s = (ArSet*)e->obj;
  if (!s || s->nmembers == 0)
    return 0;
  int argc = 2 + (int)s->nmembers;
  if (resp_append_array_hdr(c, argc) < 0 || resp_append_bulk(c, "SADD", 4) < 0 ||
      resp_append_bulk(c, e->key, e->klen) < 0)
    return -1;
  for (ArSetMember* m = s->head; m; m = m->onext) {
    if (resp_append_bulk(c, m->val, m->vlen) < 0)
      return -1;
  }
  return repl_emit_expire(c, e, now);
}

static int repl_fullsync(ArCore* core, ArConn* c) {
  if (!core || !c)
    return -1;
  uint64_t now = ar_now_ms();
  for (int tier = 0; tier < 2; ++tier) {
    ArEntry** table = (tier == 0) ? core->buckets : core->cold_buckets;
    size_t nb = (tier == 0) ? core->nbuckets : core->cold_nbuckets;
    if (!table)
      continue;
    for (size_t i = 0; i < nb; ++i) {
      for (ArEntry* e = table[i]; e; e = e->next) {
        if (e->expire_at && now >= e->expire_at)
          continue;
        int rc = 0;
        switch (e->type) {
          case AR_TYPE_STRING:
            rc = repl_sync_string(c, e, now);
            break;
          case AR_TYPE_HASH:
            rc = repl_sync_hash(c, e, now);
            break;
          case AR_TYPE_LIST:
            rc = repl_sync_list(c, e, now);
            break;
          case AR_TYPE_ZSET:
            rc = repl_sync_zset(c, e, now);
            break;
          case AR_TYPE_SET:
            rc = repl_sync_set(c, e, now);
            break;
          default:
            break;
        }
        if (rc < 0)
          return -1;
      }
    }
  }
  return 0;
}

static void repl_close_master_links(ArCore* core) {
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    ArConn* c = &core->conns[i];
    if (c->in_use && c->is_master_link)
      conn_close(core, c);
  }
}

static int repl_connect_master(ArCore* core, const char* host, int port) {
  if (!core || !host || port <= 0 || port > 65535)
    return 0;
  if (core->epfd < 0)
    return 0;
  repl_close_master_links(core);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 0;
  struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
    struct hostent* he = gethostbyname(host);
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
      close(fd);
      return 0;
    }
    memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
  }
  if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(fd);
    return 0;
  }
  set_nonblock(fd);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  ArConn* c = conn_alloc(core, fd);
  if (!c) {
    close(fd);
    return 0;
  }
  c->is_master_link = 1;
  c->authenticated = 1;
  struct epoll_event ev;
  ev.events = EPOLLIN | EPOLLET;
  ev.data.ptr = c;
  if (epoll_ctl(core->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
    conn_close(core, c);
    return 0;
  }
  if (resp_append_array_hdr(c, 1) < 0 || resp_append_bulk(c, "SYNC", 4) < 0) {
    conn_close(core, c);
    return 0;
  }
  if (flush_writes(core, c) < 0) {
    conn_close(core, c);
    return 0;
  }
  snprintf(core->master_host, sizeof(core->master_host), "%s", host);
  core->master_port = port;
  core->repl_readonly = 1;
  fprintf(stderr, "ar_repl: replicaof %s:%d (master link up)\n", host, port);
  fflush(stderr);
  return 1;
}

static int cmd_is_write(const char* cmd, size_t clen) {
  return cmd_eq(cmd, clen, "set") || cmd_eq(cmd, clen, "setnx") ||
         cmd_eq(cmd, clen, "setex") || cmd_eq(cmd, clen, "psetex") ||
         cmd_eq(cmd, clen, "getset") || cmd_eq(cmd, clen, "del") ||
         cmd_eq(cmd, clen, "unlink") || cmd_eq(cmd, clen, "append") ||
         cmd_eq(cmd, clen, "rename") || cmd_eq(cmd, clen, "renamenx") ||
         cmd_eq(cmd, clen, "expire") || cmd_eq(cmd, clen, "pexpire") ||
         cmd_eq(cmd, clen, "expireat") || cmd_eq(cmd, clen, "pexpireat") ||
         cmd_eq(cmd, clen, "flushdb") ||
         cmd_eq(cmd, clen, "mset") || cmd_eq(cmd, clen, "incr") ||
         cmd_eq(cmd, clen, "decr") || cmd_eq(cmd, clen, "incrby") ||
         cmd_eq(cmd, clen, "decrby") || cmd_eq(cmd, clen, "pin") ||
         cmd_eq(cmd, clen, "unpin") || cmd_eq(cmd, clen, "policy") ||
         cmd_eq(cmd, clen, "evict") || cmd_eq(cmd, clen, "layout") ||
         cmd_eq(cmd, clen, "plugin") || cmd_eq(cmd, clen, "save") ||
         cmd_eq(cmd, clen, "bgsave") || cmd_eq(cmd, clen, "hset") ||
         cmd_eq(cmd, clen, "hdel") || cmd_eq(cmd, clen, "hincrby") ||
         cmd_eq(cmd, clen, "lpush") || cmd_eq(cmd, clen, "rpush") ||
         cmd_eq(cmd, clen, "lpop") || cmd_eq(cmd, clen, "rpop") ||
         cmd_eq(cmd, clen, "lrem") || cmd_eq(cmd, clen, "ltrim") ||
         cmd_eq(cmd, clen, "zadd") || cmd_eq(cmd, clen, "zrem") ||
         cmd_eq(cmd, clen, "zpopmin") || cmd_eq(cmd, clen, "zpopmax") ||
         cmd_eq(cmd, clen, "sadd") || cmd_eq(cmd, clen, "srem") ||
         cmd_eq(cmd, clen, "spop") || cmd_eq(cmd, clen, "xadd") ||
         cmd_eq(cmd, clen, "persist") ||
         cmd_eq(cmd, clen, "publish");
}



/* Parse one RESP value starting at *pos; for command arrays of bulk strings.
 * Returns bytes consumed (>0), 0 if incomplete, -1 on protocol error. */
static int parse_bulk(const char* buf, size_t len, size_t pos, Arg* out,
                      size_t* next) {
  if (pos >= len || buf[pos] != '$')
    return -1;
  size_t i = pos + 1;
  int neg = 0;
  if (i < len && buf[i] == '-') {
    neg = 1;
    i++;
  }
  long n = 0;
  int digits = 0;
  while (i < len && buf[i] >= '0' && buf[i] <= '9') {
    /* Cap digit run + magnitude: rbuf hard-limit is 16MiB; reject protocol bombs. */
    if (digits > 9 || n > (16L * 1024 * 1024))
      return -1;
    n = n * 10 + (buf[i] - '0');
    i++;
    digits++;
  }
  if (!digits) {
    if (i >= len)
      return 0; /* incomplete: "$" only */
    return -1; /* non-digit in length */
  }
  if (i >= len)
    return 0;
  if (buf[i] != '\r')
    return -1;
  if (i + 1 >= len)
    return 0;
  if (buf[i + 1] != '\n')
    return -1;
  i += 2;
  if (neg) {
    /* Null bulk ($-1) is valid RESP but not a command argv element. */
    out->p = NULL;
    out->len = (size_t)-1;
    *next = i;
    return (int)(i - pos);
  }
  if (n > 16L * 1024 * 1024)
    return -1;
  if (i + (size_t)n + 2 > len)
    return 0;
  out->p = buf + i;
  out->len = (size_t)n;
  /* Redis does not check that the two bytes after the data are a CRLF — it
   * skips len+2 bytes whatever they are — so a truncated bulk shifts the
   * stream exactly the way Redis shifts it. */
  *next = i + (size_t)n + 2;
  return (int)(*next - pos);
}

/* --- Inline commands (Redis-compatible) ---
 * "PING\r\n" / "SET key value\r\n" — the telnet-style protocol Redis still
 * accepts. redis-benchmark opens with an inline PING, and a server that
 * rejects inline kills the whole benchmark run, not just that probe.
 *
 * Word splitting follows Redis: whitespace separates words, "..." and '...'
 * quote a word, and \ escapes the next byte inside or outside quotes.
 * Words are unescaped into the connection's ibuf scratch; argv entries point
 * into it, so the caller must dispatch before the next inline parse. */
#define AR_INLINE_MAX (64 * 1024)

static int inline_put(ArConn* c, char ch) {
  if (c->ibuf_len + 1 >= c->ibuf_cap) {
    size_t ncap = c->ibuf_cap ? c->ibuf_cap * 2 : 256;
    while (ncap <= c->ibuf_len + 1)
      ncap *= 2;
    char* p = (char*)realloc(c->ibuf, ncap);
    if (!p)
      return -1;
    c->ibuf = p;
    c->ibuf_cap = ncap;
  }
  c->ibuf[c->ibuf_len++] = ch;
  return 0;
}

/* Parse one inline command. Returns consumed bytes (>= 0), 0 = incomplete,
 * -1 = protocol error, -2 = unbalanced quotes, -3 = inline too big.
 * argv[0..argc) point into c->ibuf. */
static int parse_inline(ArConn* c, const char* buf, size_t len, size_t pos,
                        Arg* argv, int* argc_out) {
  size_t line_end = pos;
  while (line_end < len && buf[line_end] != '\n')
    line_end++;
  if (line_end >= len) {
    /* No terminator yet — wait for more bytes unless the line is absurd. */
    if (len - pos > AR_INLINE_MAX)
      return -3;
    return 0;
  }
  size_t content_end = line_end;
  if (content_end > pos && buf[content_end - 1] == '\r')
    content_end--;

  size_t starts[AR_MAX_ARGV];
  int argc = 0;
  int have_token = 0;
  size_t token_start = 0;
  char quote = 0;
  int escaped = 0;
  c->ibuf_len = 0;

  for (size_t i = pos; i < content_end; i++) {
    char ch = buf[i];
    if (escaped) {
      escaped = 0;
      if (!have_token) {
        token_start = c->ibuf_len;
        have_token = 1;
      }
      if (inline_put(c, ch) < 0)
        return -1;
      continue;
    }
    if (quote) {
      if (ch == '\\') {
        escaped = 1;
        continue;
      }
      if (ch == quote) {
        quote = 0;
        continue;
      }
      if (!have_token) {
        token_start = c->ibuf_len;
        have_token = 1;
      }
      if (inline_put(c, ch) < 0)
        return -1;
      continue;
    }
    if (ch == '\\') {
      escaped = 1;
      if (!have_token) {
        token_start = c->ibuf_len;
        have_token = 1;
      }
      continue;
    }
    if (ch == '"' || ch == '\'') {
      quote = ch;
      if (!have_token) {
        token_start = c->ibuf_len;
        have_token = 1;
      }
      continue;
    }
    if (ch == ' ' || ch == '\t') {
      if (have_token) {
        if (argc >= AR_MAX_ARGV)
          return -1;
        starts[argc++] = token_start;
        if (inline_put(c, '\0') < 0)
          return -1;
        have_token = 0;
      }
      continue;
    }
    if (!have_token) {
      token_start = c->ibuf_len;
      have_token = 1;
    }
    if (inline_put(c, ch) < 0)
      return -1;
  }
  if (escaped || quote) {
    /* Redis: unbalanced quotes in request. */
    return -2;
  }
  if (have_token) {
    if (argc >= AR_MAX_ARGV)
      return -1;
    starts[argc++] = token_start;
    if (inline_put(c, '\0') < 0)
      return -1;
  }
  /* Resolve pointers now that ibuf has stopped growing. */
  for (int a = 0; a < argc; a++) {
    argv[a].p = c->ibuf + starts[a];
    argv[a].len = (a + 1 < argc) ? (starts[a + 1] - starts[a] - 1)
                                  : (c->ibuf_len - starts[a] - 1);
  }
  *argc_out = argc;
  return (int)(line_end + 1 - pos);
}

/* Try parse one command array; fills argv[0..argc). Returns consumed bytes,
 * 0 incomplete, -1 error, -2 unbalanced quotes. */
/* Request-parser error codes. Redis answers each one with a specific
 * message, so the codes have to survive up to the reply site. */
#define AR_PARSE_ERR            -1
#define AR_PARSE_ERR_UNBALANCED -2
#define AR_PARSE_ERR_BIG        -3
#define AR_PARSE_ERR_MBULK_LEN  -4
#define AR_PARSE_ERR_BULK_LEN   -5
#define AR_PARSE_ERR_BAD_DOLLAR -6

/* Redis prints CR and LF as a space in "expected '$', got 'X'" so the error
 * cannot break the reply line. */
static void parse_print_byte(char* out, size_t cap, unsigned char b) {
  if (b == '\r' || b == '\n') {
    snprintf(out, cap, " ");
    return;
  }
  snprintf(out, cap, "%c", (char)b);
}

static int parse_command(ArConn* c, const char* buf, size_t len, size_t pos,
                         Arg* argv, int* argc_out, int* is_inline) {
  if (pos >= len)
    return 0;
  if (buf[pos] != '*') {
    *is_inline = 1;
    return parse_inline(c, buf, len, pos, argv, argc_out);
  }
  size_t i = pos + 1;
  long n = 0;
  int digits = 0;
  int neg = 0;
  if (i < len && buf[i] == '-') {
    neg = 1;
    i++;
  }
  while (i < len && buf[i] >= '0' && buf[i] <= '9') {
    if (digits > 9)
      return AR_PARSE_ERR_MBULK_LEN;
    n = n * 10 + (buf[i] - '0');
    i++;
    digits++;
  }
  if (!digits) {
    if (i >= len)
      return 0;
    return AR_PARSE_ERR_MBULK_LEN;
  }
  if (i >= len)
    return 0;
  if (buf[i] != '\r')
    return AR_PARSE_ERR_MBULK_LEN;
  if (i + 1 >= len)
    return 0;
  if (buf[i + 1] != '\n')
    return AR_PARSE_ERR_MBULK_LEN;
  i += 2;
  if (neg && n > 1)
    return AR_PARSE_ERR_MBULK_LEN; /* *-2 and below: invalid count */
  if (n > AR_MAX_ARGV)
    return AR_PARSE_ERR_MBULK_LEN;
  if (neg) {
    /* A null multibulk (*-1) reads as an empty command: no reply. */
    *argc_out = 0;
    return (int)(i - pos);
  }
  int argc = (int)n;
  for (int a = 0; a < argc; ++a) {
    if (i >= len)
      return 0;
    if (buf[i] != '$') {
      /* Redis names the offending byte. */
      char b[8];
      parse_print_byte(b, sizeof(b), (unsigned char)buf[i]);
      snprintf(c->perr, sizeof(c->perr), "%s", b);
      return AR_PARSE_ERR_BAD_DOLLAR;
    }
    size_t next = 0;
    int r = parse_bulk(buf, len, i, &argv[a], &next);
    if (r == 0)
      return 0;
    if (r < 0)
      return AR_PARSE_ERR_BULK_LEN;
    /* Command arrays must be bulk strings, not null bulks ($-1). */
    if (argv[a].p == NULL)
      return AR_PARSE_ERR_BULK_LEN;
    i = next;
  }
  *argc_out = argc;
  return (int)(i - pos);
}

/* Pointer-stable get without malloc: returns entry val pointer.
 * Promotes cold→hot under hot_cold layout. */
/* Returns: 1 hit, 0 miss, -1 WRONGTYPE */
static int get_ptr(ArCore* core, const char* key, size_t klen,
                   const char** val, size_t* vlen) {
  core->ops++;
  core->gets++;
  size_t b = 0;
  int tier = 0;
  ArEntry* e = ar_find_entry_ex(core, key, klen, &b, &tier);
  if (!e) {
    core->misses++;
    /* A10: sample miss under live champ */
    if (core->shadow_sample_pct > 0 &&
        (rand() % 100) < core->shadow_sample_pct) {
      core->shadow_samples++;
      core->shadow_misses++;
    }
    *val = NULL;
    *vlen = 0;
    return 0;
  }
  if (e->type != AR_TYPE_STRING) {
    *val = NULL;
    *vlen = 0;
    return -1;
  }
  core->hits++;
  if (core->shadow_sample_pct > 0 &&
      (rand() % 100) < core->shadow_sample_pct) {
    core->shadow_samples++;
    core->shadow_hits++;
  }
  ar_touch_get(core, e, b, tier);
  if (core->evict && core->evict->on_get)
    core->evict->on_get(core, e);
  *val = e->val;
  *vlen = e->vlen;
  return 1;
}

static int pass_eq(const char* a, size_t alen, const char* pass) {
  if (!pass)
    return 0;
  size_t n = strlen(pass);
  if (alen != n)
    return 0;
  return memcmp(a, pass, n) == 0;
}

static int cmd_allowed_unauth(const char* cmd, size_t clen) {
  return cmd_eq(cmd, clen, "auth") || cmd_eq(cmd, clen, "ping") ||
         cmd_eq(cmd, clen, "quit") || cmd_eq(cmd, clen, "hello");
}


static uint64_t ar_now_us(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000ull);
}

static void slowlog_push(ArCore* core, uint64_t us, Arg* argv, int argc) {
  if (!core)
    return;
  int maxl = core->slowlog_max_len;
  if (maxl <= 0)
    return;
  if (maxl > AR_SLOWLOG_MAX)
    maxl = AR_SLOWLOG_MAX;
  ArSlowEntry* e = &core->slowlog[core->slowlog_head];
  e->id = core->slowlog_next_id++;
  e->unix_ts = (int64_t)time(NULL);
  e->duration_us = us;
  e->argc = argc < AR_SLOWLOG_ARGV ? argc : AR_SLOWLOG_ARGV;
  for (int i = 0; i < e->argc; ++i) {
    size_t n = argv[i].len;
    if (n >= AR_SLOWLOG_ARG_LEN)
      n = AR_SLOWLOG_ARG_LEN - 1;
    if (n && argv[i].p)
      memcpy(e->args[i], argv[i].p, n);
    e->args[i][n] = '\0';
    e->alens[i] = n;
  }
  core->slowlog_head = (core->slowlog_head + 1) % maxl;
  if (core->slowlog_len < maxl)
    core->slowlog_len++;
}

static void note_cmd_latency(ArCore* core, uint64_t us, Arg* argv, int argc) {
  if (!core)
    return;
  core->cmd_latency_sum_us += us;
  core->cmd_latency_samples++;
  if (us < 1000)
    core->cmd_lt_1ms++;
  else if (us < 10000)
    core->cmd_lt_10ms++;
  else if (us < 100000)
    core->cmd_lt_100ms++;
  else
    core->cmd_ge_100ms++;
  /* 0 = log all (Redis-ish); negative disabled via CONFIG guard */
  if (core->slowlog_slower_than_us >= 0 &&
      us >= (uint64_t)core->slowlog_slower_than_us) {
    core->slowlog_count++;
    /* Do not record SLOWLOG itself (RESET would immediately re-fill the ring). */
    if (argv && argc > 0 && !cmd_eq(argv[0].p, argv[0].len, "slowlog"))
      slowlog_push(core, us, argv, argc);
  }
}

static int connected_clients(ArCore* core) {
  int n = 0;
  for (int i = 0; i < AR_MAX_CONN; ++i)
    if (core->conns[i].in_use)
      n++;
  return n;
}

static int pubsub_is_allowed(const char* cmd, size_t clen) {
  return cmd_eq(cmd, clen, "subscribe") || cmd_eq(cmd, clen, "unsubscribe") ||
         cmd_eq(cmd, clen, "psubscribe") || cmd_eq(cmd, clen, "punsubscribe") ||
         cmd_eq(cmd, clen, "ping") || cmd_eq(cmd, clen, "quit") ||
         cmd_eq(cmd, clen, "reset");
}

static int reply_pubsub_msg(ArConn* c, const char* kind, size_t klen,
                            const char* chan, size_t clen, int64_t nsubs) {
  /* *3\r\n $kind $chan :nsubs  OR for message *3 kind chan payload */
  if (resp_append_array_hdr(c, 3) < 0)
    return -1;
  if (resp_append_bulk(c, kind, klen) < 0)
    return -1;
  if (resp_append_bulk(c, chan, clen) < 0)
    return -1;
  return reply_int(c, nsubs);
}

static int conn_subscribed(ArConn* c, const char* chan, size_t clen) {
  for (int i = 0; i < c->nsubs; ++i) {
    if (c->sub_clens[i] == clen &&
        memcmp(c->sub_channels[i], chan, clen) == 0)
      return 1;
  }
  return 0;
}

static int conn_add_sub(ArConn* c, const char* chan, size_t clen) {
  if (conn_subscribed(c, chan, clen))
    return c->nsubs;
  if (c->nsubs >= AR_PUBSUB_MAX)
    return -1;
  char* dup = ar_xmemdup(chan, clen);
  if (!dup)
    return -1;
  c->sub_channels[c->nsubs] = dup;
  c->sub_clens[c->nsubs] = clen;
  c->nsubs++;
  c->pubsub_mode = 1;
  return c->nsubs;
}

static int conn_del_sub(ArConn* c, const char* chan, size_t clen) {
  for (int i = 0; i < c->nsubs; ++i) {
    if (c->sub_clens[i] == clen &&
        memcmp(c->sub_channels[i], chan, clen) == 0) {
      free(c->sub_channels[i]);
      for (int j = i; j + 1 < c->nsubs; ++j) {
        c->sub_channels[j] = c->sub_channels[j + 1];
        c->sub_clens[j] = c->sub_clens[j + 1];
      }
      c->nsubs--;
      if (c->nsubs == 0)
        c->pubsub_mode = 0;
      return c->nsubs;
    }
  }
  return c->nsubs;
}

static int publish_local(ArCore* core, const char* chan, size_t clen,
                         const char* msg, size_t mlen) {
  int receivers = 0;
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    ArConn* sub = &core->conns[i];
    if (!sub->in_use || !sub->pubsub_mode)
      continue;
    if (!conn_subscribed(sub, chan, clen))
      continue;
    if (resp_append_array_hdr(sub, 3) < 0)
      continue;
    if (resp_append_bulk(sub, "message", 7) < 0)
      continue;
    if (resp_append_bulk(sub, chan, clen) < 0)
      continue;
    if (resp_append_bulk(sub, msg, mlen) < 0)
      continue;
    if (flush_writes(core, sub) < 0) {
      /* keep message buffered; arm EPOLLOUT */
      struct epoll_event ev;
      ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
      ev.data.ptr = sub;
      epoll_ctl(core->epfd, EPOLL_CTL_MOD, sub->fd, &ev);
      sub->want_write = 1;
    } else if (sub->wlen > sub->woff) {
      struct epoll_event ev;
      ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
      ev.data.ptr = sub;
      epoll_ctl(core->epfd, EPOLL_CTL_MOD, sub->fd, &ev);
      sub->want_write = 1;
    }
    receivers++;
  }
  return receivers;
}


static void note_last_cmd(ArConn* c, const char* cmd, size_t clen) {
  if (!c)
    return;
  size_t n = clen < sizeof(c->last_cmd) - 1 ? clen : sizeof(c->last_cmd) - 1;
  for (size_t i = 0; i < n; ++i) {
    char ch = cmd[i];
    if (ch >= 'A' && ch <= 'Z')
      ch = (char)(ch - 'A' + 'a');
    c->last_cmd[i] = ch;
  }
  c->last_cmd[n] = '\0';
}

/* After durable CONFIG SET: best-effort rewrite (ignore if no path / fail). */
static int config_set_ok(ArCore* core, ArConn* c) {
  if (core->config_path[0] && !ar_config_rewrite(core)) {
    /* Still OK to client — file may be unwritable; ops can CONFIG REWRITE. */
    fprintf(stderr, "ar_server: CONFIG auto-rewrite failed (%s)\n",
            core->config_path);
  }
  return reply_ok(c);
}


/* SINTER / SUNION / SDIFF over one or more sets.
 *
 * The members of every key are collected first; a key that holds another
 * type is a wrong type, a key that is missing contributes an empty set.
 * SINTER and SDIFF keep the order of the first set, SUNION the order of
 * the sets in the order they come in.
 *
 * Returns 0 on success (the caller frees the members), -1 for a wrong type
 * and -2 when the allocation failed.
 */
static int set_op_collect(ArCore* core, const char* op, Arg* argv, int argc,
                          char*** outp, size_t** outlensp, int* noutp) {
  *outp = NULL;
  *outlensp = NULL;
  *noutp = 0;
  int nkeys = argc - 1;
  if (nkeys < 1)
    return -2;
  char*** vals = (char***)calloc((size_t)nkeys, sizeof(char**));
  size_t** lens = (size_t**)calloc((size_t)nkeys, sizeof(size_t*));
  int* counts = (int*)calloc((size_t)nkeys, sizeof(int));
  if (!vals || !lens || !counts) {
    free(vals);
    free(lens);
    free(counts);
    return -2;
  }
  int wt = 0;
  int rc = 0;
  for (int i = 0; i < nkeys; ++i) {
    char** v = NULL;
    size_t* l = NULL;
    int n = 0;
    int got =
        ar_set_smembers(core, argv[i + 1].p, argv[i + 1].len, &v, &l, &n, &wt);
    if (wt || got < 0) {
      rc = -1;
      free(v);
      free(l);
      break;
    }
    vals[i] = v;
    lens[i] = l;
    counts[i] = n;
  }
  if (rc == 0) {
    int inter = strcmp(op, "sinter") == 0;
    int diff = strcmp(op, "sdiff") == 0;
    /* the result holds at most every member of every set */
    int cap = 0;
    for (int i = 0; i < nkeys; ++i)
      cap += counts[i];
    char** out = (char**)calloc((size_t)(cap ? cap : 1), sizeof(char*));
    size_t* outlens = (size_t*)calloc((size_t)(cap ? cap : 1), sizeof(size_t));
    int nout = 0;
    if (!out || !outlens) {
      rc = -2;
      free(out);
      free(outlens);
    } else {
      /* SINTER and SDIFF walk the first set, SUNION walks all of them */
      int walk = (inter || diff) ? 1 : nkeys;
      for (int i = 0; i < walk; ++i) {
        for (int j = 0; j < counts[i]; ++j) {
          int in_all = 1;
          int in_none = 0;
          for (int k = 0; k < nkeys; ++k) {
            if (k == i)
              continue;
            /* the union only looks at the sets before this one */
            if (!inter && !diff && k > i)
              continue;
            int found = 0;
            for (int m = 0; m < counts[k]; ++m) {
              if (lens[k][m] == lens[i][j] &&
                  memcmp(vals[k][m], vals[i][j], lens[i][j]) == 0) {
                found = 1;
                break;
              }
            }
            if (found)
              in_none = 1;
            else
              in_all = 0;
          }
          int keep;
          if (inter)
            keep = in_all;      /* in every set */
          else if (diff)
            keep = !in_none;    /* in the first set only */
          else
            keep = !in_none;    /* in the union only once */
          if (!keep)
            continue;
          out[nout] = ar_xmemdup(vals[i][j], lens[i][j]);
          if (!out[nout])
            break;
          outlens[nout] = lens[i][j];
          nout++;
        }
      }
      *outp = out;
      *outlensp = outlens;
      *noutp = nout;
    }
  }
  for (int i = 0; i < nkeys; ++i) {
    if (!vals[i])
      continue;
    for (int j = 0; j < counts[i]; ++j)
      free(vals[i][j]);
    free(vals[i]);
    free(lens[i]);
  }
  free(vals);
  free(lens);
  free(counts);
  return rc;
}

/* the reply for SINTER / SUNION / SDIFF */
static int set_op_reply(ArCore* core, ArConn* c, const char* op, Arg* argv,
                        int argc) {
  if (argc < 2) {
    char msg[80];
    snprintf(msg, sizeof(msg), "ERR wrong number of arguments for '%s' command",
             op);
    return reply_err(c, msg);
  }
  char** out = NULL;
  size_t* outlens = NULL;
  int nout = 0;
  int rc = set_op_collect(core, op, argv, argc, &out, &outlens, &nout);
  if (rc == -1)
    return reply_err(
        c, "WRONGTYPE Operation against a key holding the wrong kind of value");
  if (rc == -2)
    return reply_err(c, "ERR out of memory");
  char hdr[32];
  int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", nout);
  int r = 0;
  if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
    r = -1;
  } else {
    for (int i = 0; i < nout; ++i) {
      if (reply_bulk(c, out[i], outlens[i]) < 0) {
        r = -1;
        break;
      }
    }
  }
  for (int i = 0; i < nout; ++i)
    free(out[i]);
  free(out);
  free(outlens);
  return r;
}

static int dispatch(ArCore* core, ArConn* c, Arg* argv, int argc) {
  if (argc < 1)
    return reply_err(c, "ERR empty command");
  const char* cmd = argv[0].p;
  size_t clen = argv[0].len;
  note_last_cmd(c, cmd, clen);

  /* P0.4: requirepass — unauthenticated clients limited to AUTH/PING/QUIT/HELLO */
  if (core->requirepass && core->requirepass[0] && !c->authenticated &&
      !cmd_allowed_unauth(cmd, clen))
    return reply_err(c, "NOAUTH Authentication required.");

  /* P2.14: replica is read-only for client writes (master link may apply). */
  if (core->repl_readonly && cmd_is_write(cmd, clen) && !c->is_master_link)
    return reply_err(c, "READONLY You can't write against a read only replica.");

  /* P2.14: CONFIG SET/REWRITE denied on replica (CONFIG GET ok). */
  if (core->repl_readonly && !c->is_master_link && cmd_eq(cmd, clen, "config") &&
      argc >= 2 &&
      (cmd_eq(argv[1].p, argv[1].len, "set") ||
       cmd_eq(argv[1].p, argv[1].len, "rewrite")))
    return reply_err(c, "READONLY You can't write against a read only replica.");

  /* P3.17b — pubsub mode restricts commands */
  if (c->pubsub_mode && !pubsub_is_allowed(cmd, clen))
    return reply_err(c, "ERR only (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT allowed in this context");

  /* T2.12 — WATCH / UNWATCH (optimistic locking for MULTI/EXEC) */
  if (cmd_eq(cmd, clen, "watch")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'watch' command");
    if (c->in_multi)
      return reply_err(c, "ERR WATCH inside MULTI is not allowed");
    int watch_before = c->watch_n;
    for (int ai = 1; ai < argc; ++ai) {
      int exists = 0;
      for (int w = 0; w < c->watch_n; ++w) {
        if (c->watch_klens[w] == argv[ai].len &&
            memcmp(c->watch_keys[w], argv[ai].p, argv[ai].len) == 0) {
          exists = 1;
          break;
        }
      }
      if (exists)
        continue;
      if (c->watch_n >= AR_WATCH_MAX)
        return reply_err(c, "ERR WATCH key limit exceeded");
      char* k = ar_xmemdup(argv[ai].p, argv[ai].len);
      if (!k) {
        if (watch_before == 0 && c->watch_n > 0)
          core->nwatchers++;
        return reply_err(c, "ERR OOM");
      }
      c->watch_keys[c->watch_n] = k;
      c->watch_klens[c->watch_n] = argv[ai].len;
      c->watch_n++;
    }
    if (watch_before == 0 && c->watch_n > 0)
      core->nwatchers++;
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "unwatch")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'unwatch' command");
    watch_clear(core, c);
    return reply_ok(c);
  }

  /* P3.17a — MULTI/EXEC/DISCARD */
  if (cmd_eq(cmd, clen, "multi")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'multi' command");
    if (c->in_multi)
      return reply_err(c, "ERR MULTI calls can not be nested");
    c->in_multi = 1;
    c->multi_n = 0;
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "discard")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'discard' command");
    if (!c->in_multi)
      return reply_err(c, "ERR DISCARD without MULTI");
    multi_clear(c);
    watch_clear(core, c);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "exec")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'exec' command");
    if (!c->in_multi)
      return reply_err(c, "ERR EXEC without MULTI");
    if (c->watch_dirty) {
      multi_clear(c);
      watch_clear(core, c);
      return reply_null_array(c);
    }
    int nq = c->multi_n;
    c->in_multi = 0; /* run without re-queuing */
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", nq);
    if (wbuf_append(c, hdr, (size_t)hn) < 0) {
      multi_clear(c);
      watch_clear(core, c);
      return -1;
    }
    for (int qi = 0; qi < nq; ++qi) {
      ArQueuedCmd* q = &c->multi_q[qi];
      Arg qargv[AR_MULTI_ARGV];
      for (int a = 0; a < q->argc; ++a) {
        qargv[a].p = q->args[a];
        qargv[a].len = q->alens[a];
      }
      if (dispatch(core, c, qargv, q->argc) < 0) {
        multi_clear(c);
        watch_clear(core, c);
        return -1;
      }
    }
    multi_clear(c);
    watch_clear(core, c);
    return 0;
  }
  /* Inside MULTI: queue (except handled above). */
  if (c->in_multi) {
    if (c->multi_n >= AR_MULTI_MAX)
      return reply_err(c, "ERR MULTI queue is full");
    if (argc > AR_MULTI_ARGV)
      return reply_err(c, "ERR too many arguments to queue");
    ArQueuedCmd* q = &c->multi_q[c->multi_n];
    q->argc = argc;
    for (int a = 0; a < argc; ++a) {
      q->args[a] = ar_xmemdup(argv[a].p, argv[a].len);
      q->alens[a] = argv[a].len;
      if (!q->args[a]) {
        for (int j = 0; j < a; ++j)
          free(q->args[j]);
        q->argc = 0;
        return reply_err(c, "ERR OOM");
      }
    }
    c->multi_n++;
    return wbuf_append(c, "+QUEUED\r\n", 9);
  }

  /* P2.14 — SYNC: mark feed + full sync (no +OK; stream SET commands). */
  if (cmd_eq(cmd, clen, "sync")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'sync' command");
    if (core->repl_readonly)
      return reply_err(c, "ERR SYNC against a replica");
    if (!c->is_replica) {
      c->is_replica = 1;
      core->nreplicas++;
    }
    if (repl_fullsync(core, c) < 0)
      return reply_err(c, "ERR sync failed");
    return 0;
  }

  /* P2.14 — REPLICAOF host port | REPLICAOF NO ONE */
  if (cmd_eq(cmd, clen, "replicaof") || cmd_eq(cmd, clen, "slaveof")) {
    if (argc == 3 && cmd_eq(argv[1].p, argv[1].len, "no") &&
        cmd_eq(argv[2].p, argv[2].len, "one")) {
      repl_close_master_links(core);
      core->repl_readonly = 0;
      core->master_host[0] = '\0';
      core->master_port = 0;
      return reply_ok(c);
    }
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'replicaof' command");
    char host[64];
    char portbuf[16];
    size_t hl = argv[1].len < sizeof(host) - 1 ? argv[1].len : sizeof(host) - 1;
    size_t pl = argv[2].len < sizeof(portbuf) - 1 ? argv[2].len : sizeof(portbuf) - 1;
    memcpy(host, argv[1].p, hl);
    host[hl] = '\0';
    memcpy(portbuf, argv[2].p, pl);
    portbuf[pl] = '\0';
    int port = atoi(portbuf);
    if (port <= 0)
      return reply_err(c, "ERR invalid port");
    if (!repl_connect_master(core, host, port))
      return reply_err(c, "ERR replicaof connect failed");
    return reply_ok(c);
  }

  if (cmd_eq(cmd, clen, "auth")) {
    if (!core->requirepass || !core->requirepass[0])
      return reply_err(c, "ERR AUTH called without any password configured for "
                          "the default user. Are you sure your configuration "
                          "is correct?");
    const char* pw;
    size_t pwlen;
    if (argc == 2) {
      pw = argv[1].p;
      pwlen = argv[1].len;
    } else if (argc == 3) {
      /* Redis 6 ACL form: AUTH username password — username ignored */
      pw = argv[2].p;
      pwlen = argv[2].len;
    } else {
      return reply_err(c, "ERR wrong number of arguments for 'auth' command");
    }
    if (pass_eq(pw, pwlen, core->requirepass)) {
      c->authenticated = 1;
      return reply_ok(c);
    }
    return reply_err(c, "WRONGPASS invalid username-password pair");
  }
  if (cmd_eq(cmd, clen, "hello")) {
    /* Minimal HELLO: optional AUTH inline; reply simple map-ish array */
    for (int i = 1; i + 1 < argc; ++i) {
      if (cmd_eq(argv[i].p, argv[i].len, "auth")) {
        if (i + 2 < argc) {
          /* AUTH user pass */
          if (core->requirepass && core->requirepass[0] &&
              pass_eq(argv[i + 2].p, argv[i + 2].len, core->requirepass))
            c->authenticated = 1;
          else if (core->requirepass && core->requirepass[0])
            return reply_err(c, "WRONGPASS invalid username-password pair");
        } else if (i + 1 < argc) {
          if (core->requirepass && core->requirepass[0] &&
              pass_eq(argv[i + 1].p, argv[i + 1].len, core->requirepass))
            c->authenticated = 1;
          else if (core->requirepass && core->requirepass[0])
            return reply_err(c, "WRONGPASS invalid username-password pair");
        }
      }
    }
    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "*4\r\n$6\r\nserver\r\n$10\r\naura-redis\r\n"
                     "$7\r\nversion\r\n$3\r\n0.1\r\n");
    if (n < 0)
      return reply_err(c, "ERR hello");
    return wbuf_append(c, buf, (size_t)n);
  }

  if (cmd_eq(cmd, clen, "ping")) {
    if (argc == 1)
      return reply_pong(c);
    if (argc == 2)
      return reply_bulk(c, argv[1].p, argv[1].len);
    return reply_err(c, "ERR wrong number of arguments for 'ping' command");
  }
  if (cmd_eq(cmd, clen, "echo")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'echo' command");
    return reply_bulk(c, argv[1].p, argv[1].len);
  }
  if (cmd_eq(cmd, clen, "quit")) {
    reply_ok(c);
    c->should_close = 1;
    return 0;
  }
  if (cmd_eq(cmd, clen, "shutdown")) {
    /* Alias of SIGTERM path: stop accept, drain, exit 0. Optional NOSAVE/SAVE ignored
     * (aura-rdb is explicit SAVE only; no auto-dump on shutdown). */
    if (argc > 2)
      return reply_err(c, "ERR wrong number of arguments for 'shutdown' command");
    reply_ok(c);
    c->should_close = 1;
    core->quit = 1;
    core->shutting_down = 1;
    return 0;
  }
  /* P2.13 — SAVE / BGSAVE (aura-rdb snapshot) */
  if (cmd_eq(cmd, clen, "save")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'save' command");
    if (!ar_rdb_save(core))
      return reply_err(c, "ERR save failed");
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "bgsave")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'bgsave' command");
    int rc = ar_rdb_bgsave(core);
    if (rc < 0)
      return reply_err(c, "ERR Background save already in progress");
    if (rc == 0)
      return reply_err(c, "ERR bgsave failed");
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "get")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'get' command");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_null_bulk(c);
    return reply_bulk(c, v, vl);
  }
  if (cmd_eq(cmd, clen, "reset")) {
    /* RESET — drop the connection state and answer +RESET. */
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'reset' command");
    c->name[0] = '\0';
    c->last_cmd[0] = '\0';
    c->in_multi = 0;
    c->multi_n = 0;
    return reply_simple(c, "RESET", 5);
  }
  if (cmd_eq(cmd, clen, "getdel")) {
    /* GETDEL key — return the value and delete the key. */
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'getdel' command");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_null_bulk(c);
    /* Reply before the delete: the value lives in the entry, and deleting
     * frees it. */
    int rc = reply_bulk(c, v, vl);
    ar_del_bin(core, argv[1].p, argv[1].len);
    repl_propagate(core, argv, argc);
    return rc;
  }
  if (cmd_eq(cmd, clen, "getex")) {
    /* GETEX key [EX seconds|PX millis|PERSIST] */
    if (argc < 2 || argc > 4)
      return reply_err(c, "ERR wrong number of arguments for 'getex' command");
    /* redis checks the options before it reads the key */
    int persist = 0, ex = 0, px = 0;
    int64_t n = 0;
    if (argc == 3) {
      if (cmd_eq(argv[2].p, argv[2].len, "persist"))
        persist = 1;
      else
        return reply_err(c, "ERR syntax error");
    } else if (argc == 4) {
      char nbuf[32];
      if (argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
        return reply_err(c, "ERR value is not an integer or out of range");
      memcpy(nbuf, argv[3].p, argv[3].len);
      nbuf[argv[3].len] = '\0';
      n = (int64_t)atoll(nbuf);
      if (cmd_eq(argv[2].p, argv[2].len, "ex"))
        ex = 1;
      else if (cmd_eq(argv[2].p, argv[2].len, "px"))
        px = 1;
      else
        return reply_err(c, "ERR syntax error");
    }
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_null_bulk(c);
    if (persist)
      ar_expire(core, argv[1].p, argv[1].len, 0);
    else if (ex)
      ar_expire(core, argv[1].p, argv[1].len, n);
    else if (px)
      ar_pexpire(core, argv[1].p, argv[1].len, n);
    repl_propagate(core, argv, argc);
    return reply_bulk(c, v, vl);
  }
  if (cmd_eq(cmd, clen, "getrange")) {
    /* GETRANGE key start end — negative indexes count from the end. */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'getrange' command");
    int64_t start = 0, stop = 0;
    if (!parse_i64(argv[2].p, argv[2].len, &start) ||
        !parse_i64(argv[3].p, argv[3].len, &stop))
      return reply_err(c, "ERR value is not an integer or out of range");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_bulk(c, "", 0);
    int64_t n = (int64_t)vl;
    if (start < 0)
      start += n;
    if (stop < 0)
      stop += n;
    if (start < 0)
      start = 0;
    if (stop >= n)
      stop = n - 1;
    if (start > stop || start >= n)
      return reply_bulk(c, "", 0);
    return reply_bulk(c, v + start, (size_t)(stop - start + 1));
  }
  if (cmd_eq(cmd, clen, "msetnx")) {
    /* MSETNX key value [key value ...] — set only when no key exists. */
    if (argc < 3 || (argc - 1) % 2 != 0)
      return reply_err(c, "ERR wrong number of arguments for 'msetnx' command");
    for (int i = 1; i + 1 < argc; i += 2) {
      if (ar_exists_bin(core, argv[i].p, argv[i].len))
        return reply_int(c, 0);
    }
    for (int i = 1; i + 1 < argc; i += 2)
      ar_set_bin(core, argv[i].p, argv[i].len, argv[i + 1].p, argv[i + 1].len);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, 1);
  }
  if (cmd_eq(cmd, clen, "incrbyfloat")) {
    /* INCRBYFLOAT key delta — redis formats the result like %.17g with the
     * trailing zeroes trimmed. */
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'incrbyfloat' command");
    char dbuf[64];
    if (argv[2].len == 0 || argv[2].len >= sizeof(dbuf))
      return reply_err(c, "ERR value is not a valid float");
    memcpy(dbuf, argv[2].p, argv[2].len);
    dbuf[argv[2].len] = '\0';
    char* endp = NULL;
    double delta = strtod(dbuf, &endp);
    if (!endp || *endp != '\0')
      return reply_err(c, "ERR value is not a valid float");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    double cur = 0;
    if (gr) {
      char vbuf[64];
      if (vl == 0 || vl >= sizeof(vbuf))
        return reply_err(c, "ERR value is not a valid float");
      memcpy(vbuf, v, vl);
      vbuf[vl] = '\0';
      char* e2 = NULL;
      cur = strtod(vbuf, &e2);
      if (!e2 || *e2 != '\0')
        return reply_err(c, "ERR value is not a valid float");
    }
    double nv = cur + delta;
    /* NaN and the infinities are rejected, like redis does. */
    if (nv != nv || nv > 1.7976931348623157e308 || nv < -1.7976931348623157e308)
      return reply_err(c, "ERR increment would produce NaN or Infinity");
    char out[64];
    int n = snprintf(out, sizeof(out), "%.17g", nv);
    if (strchr(out, '.')) {
      char* p = out + n - 1;
      while (*p == '0') {
        p--;
        n--;
      }
      if (*p == '.')
        n--;
    }
    ar_set_bin(core, argv[1].p, argv[1].len, out, (size_t)n);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_bulk(c, out, (size_t)n);
  }
  if (cmd_eq(cmd, clen, "setrange")) {
    /* SETRANGE key offset value — overwrite in place, padding with NULs. */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'setrange' command");
    char obuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(obuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(obuf, argv[2].p, argv[2].len);
    obuf[argv[2].len] = '\0';
    int64_t off = (int64_t)atoll(obuf);
    if (off < 0)
      return reply_err(c, "ERR offset is out of range");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    size_t curlen = gr ? vl : 0;
    size_t vlen = argv[3].len;
    /* an empty value changes nothing, like redis */
    if (vlen == 0)
      return reply_int(c, 0);
    size_t total = (size_t)off + vlen;
    if (total > curlen)
      total = total; /* the value grows to the offset + the new bytes */
    char* buf = (char*)malloc(total ? total : 1);
    if (!buf)
      return reply_err(c, "ERR out of memory");
    if (gr && curlen)
      memcpy(buf, v, curlen);
    if (total > curlen)
      memset(buf + curlen, 0, total - curlen);
    memcpy(buf + off, argv[3].p, vlen);
    ar_set_bin(core, argv[1].p, argv[1].len, buf, total);
    free(buf);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, (int64_t)total);
  }
  if (cmd_eq(cmd, clen, "set")) {
    /* SET key value [NX|XX] [EX|PX|EXAT|PXAT|KEEPTTL] — Redis cache subset (no GET) */
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'set' command");
    int nx = 0, xx = 0, keepttl = 0, getold = 0;
    int64_t ex_sec = -1; /* -1 = unset */
    int64_t px_ms = -1;
    int64_t exat_sec = -1;
    int64_t pxat_ms = -1;
    for (int oi = 3; oi < argc; ) {
      if (cmd_eq(argv[oi].p, argv[oi].len, "nx")) {
        if (xx)
          return reply_err(c, "ERR syntax error");
        nx = 1;
        oi++;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "xx")) {
        if (nx)
          return reply_err(c, "ERR syntax error");
        xx = 1;
        oi++;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "keepttl")) {
        if (ex_sec >= 0 || px_ms >= 0 || exat_sec >= 0 || pxat_ms >= 0)
          return reply_err(c, "ERR syntax error");
        keepttl = 1;
        oi++;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "ex")) {
        if (oi + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        if (ex_sec >= 0 || px_ms >= 0 || exat_sec >= 0 || pxat_ms >= 0 || keepttl)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[oi + 1].len == 0 || argv[oi + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR invalid expire time in 'set'");
        memcpy(nbuf, argv[oi + 1].p, argv[oi + 1].len);
        nbuf[argv[oi + 1].len] = '\0';
        ex_sec = (int64_t)atoll(nbuf);
        if (ex_sec <= 0)
          return reply_err(c, "ERR invalid expire time in 'set'");
        oi += 2;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "px")) {
        if (oi + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        if (ex_sec >= 0 || px_ms >= 0 || exat_sec >= 0 || pxat_ms >= 0 || keepttl)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[oi + 1].len == 0 || argv[oi + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR invalid expire time in 'set'");
        memcpy(nbuf, argv[oi + 1].p, argv[oi + 1].len);
        nbuf[argv[oi + 1].len] = '\0';
        px_ms = (int64_t)atoll(nbuf);
        if (px_ms <= 0)
          return reply_err(c, "ERR invalid expire time in 'set'");
        oi += 2;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "exat")) {
        if (oi + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        if (ex_sec >= 0 || px_ms >= 0 || exat_sec >= 0 || pxat_ms >= 0 || keepttl)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[oi + 1].len == 0 || argv[oi + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR invalid expire time in 'set'");
        memcpy(nbuf, argv[oi + 1].p, argv[oi + 1].len);
        nbuf[argv[oi + 1].len] = '\0';
        exat_sec = (int64_t)atoll(nbuf);
        if (exat_sec <= 0)
          return reply_err(c, "ERR invalid expire time in 'set'");
        oi += 2;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "pxat")) {
        if (oi + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        if (ex_sec >= 0 || px_ms >= 0 || exat_sec >= 0 || pxat_ms >= 0 || keepttl)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[oi + 1].len == 0 || argv[oi + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR invalid expire time in 'set'");
        memcpy(nbuf, argv[oi + 1].p, argv[oi + 1].len);
        nbuf[argv[oi + 1].len] = '\0';
        pxat_ms = (int64_t)atoll(nbuf);
        if (pxat_ms <= 0)
          return reply_err(c, "ERR invalid expire time in 'set'");
        oi += 2;
      } else if (cmd_eq(argv[oi].p, argv[oi].len, "get")) {
        getold = 1;
        oi++;
      } else {
        return reply_err(c, "ERR syntax error");
      }
    }
    int exists = ar_exists_bin(core, argv[1].p, argv[1].len);
    if (nx && exists)
      return reply_null_bulk(c);
    if (xx && !exists)
      return reply_null_bulk(c);
    /* SET ... GET: the old value is the reply, so read it before the write. */
    char* oldval = NULL;
    size_t oldlen = 0;
    int hadold = 0;
    if (getold) {
      const char* ov = NULL;
      size_t ol = 0;
      int og = get_ptr(core, argv[1].p, argv[1].len, &ov, &ol);
      if (og < 0)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      if (og) {
        oldval = (char*)malloc(ol ? ol : 1);
        if (!oldval)
          return reply_err(c, "ERR OOM");
        memcpy(oldval, ov, ol);
        oldlen = ol;
        hadold = 1;
      }
    }
    int ok;
    if (ex_sec > 0)
      ok = ar_set_bin_ex(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                         ex_sec);
    else if (px_ms > 0)
      ok = ar_set_bin_px(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                         px_ms);
    else if (exat_sec > 0) {
      core->ops++;
      core->sets++;
      ok = ar_entry_set_ex(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           (uint64_t)exat_sec * 1000ull);
    } else if (pxat_ms > 0) {
      core->ops++;
      core->sets++;
      ok = ar_entry_set_ex(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           (uint64_t)pxat_ms);
    } else if (keepttl) {
      uint64_t keep = 0;
      size_t b0 = 0;
      int tier0 = 0;
      ArEntry* e0 = ar_find_entry_ex(core, argv[1].p, argv[1].len, &b0, &tier0);
      if (e0)
        keep = e0->expire_at;
      core->ops++;
      core->sets++;
      ok = ar_entry_set_ex(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           keep);
    } else {
      core->ops++;
      core->sets++;
      ok = ar_entry_set(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len);
    }
    if (!ok)
      return reply_err(c, "ERR OOM");
    if (getold) {
      repl_propagate(core, argv, argc);
      if (!hadold)
        return reply_null_bulk(c);
      int rc = reply_bulk(c, oldval, oldlen);
      free(oldval);
      return rc;
    }
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "setnx")) {
    /* SETNX key value — integer 1/0 (alias of SET NX) */
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'setnx' command");
    if (ar_exists_bin(core, argv[1].p, argv[1].len))
      return reply_int(c, 0);
    core->ops++;
    core->sets++;
    if (!ar_entry_set(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len))
      return reply_err(c, "ERR OOM");
    repl_propagate(core, argv, argc);
    return reply_int(c, 1);
  }
  if (cmd_eq(cmd, clen, "setex")) {
    /* SETEX key seconds value — Redis order; uses ar_set_bin_ex */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'setex' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR invalid expire time in 'setex' command");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t sec = (int64_t)atoll(nbuf);
    if (sec <= 0)
      return reply_err(c, "ERR invalid expire time in 'setex' command");
    if (!ar_set_bin_ex(core, argv[1].p, argv[1].len, argv[3].p, argv[3].len,
                       sec))
      return reply_err(c, "ERR OOM");
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "psetex")) {
    /* PSETEX key milliseconds value — uses ar_set_bin_px */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'psetex' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR invalid expire time in 'psetex' command");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t ms = (int64_t)atoll(nbuf);
    if (ms <= 0)
      return reply_err(c, "ERR invalid expire time in 'psetex' command");
    if (!ar_set_bin_px(core, argv[1].p, argv[1].len, argv[3].p, argv[3].len,
                       ms))
      return reply_err(c, "ERR OOM");
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "getset")) {
    /* GETSET key value — old bulk/null then SET (clears TTL) */
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'getset' command");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    char* old = NULL;
    size_t oldlen = 0;
    if (gr) {
      old = (char*)malloc(vl ? vl : 1);
      if (!old)
        return reply_err(c, "ERR OOM");
      if (vl)
        memcpy(old, v, vl);
      oldlen = vl;
    }
    /* get_ptr already counted ops/gets; count the write half */
    core->sets++;
    if (!ar_entry_set(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len)) {
      free(old);
      return reply_err(c, "ERR OOM");
    }
    repl_propagate(core, argv, argc);
    if (!gr) {
      free(old);
      return reply_null_bulk(c);
    }
    int rc = reply_bulk(c, old, oldlen);
    free(old);
    return rc;
  }
  if (cmd_eq(cmd, clen, "expire")) {
    /* EXPIRE key seconds [NX|XX|GT|LT] */
    if (argc < 3 || argc > 4)
      return reply_err(c, "ERR wrong number of arguments for 'expire' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t sec = (int64_t)atoll(nbuf);
    int nx = 0, xx = 0, gt = 0, lt = 0;
    if (argc == 4) {
      /* redis takes the option in any case and names the unknown one */
      if (cmd_eq(argv[3].p, argv[3].len, "nx"))
        nx = 1;
      else if (cmd_eq(argv[3].p, argv[3].len, "xx"))
        xx = 1;
      else if (cmd_eq(argv[3].p, argv[3].len, "gt"))
        gt = 1;
      else if (cmd_eq(argv[3].p, argv[3].len, "lt"))
        lt = 1;
      else {
        char opt[32];
        size_t n = argv[3].len < sizeof(opt) - 1 ? argv[3].len : sizeof(opt) - 1;
        memcpy(opt, argv[3].p, n);
        opt[n] = '\0';
        char msg[64];
        snprintf(msg, sizeof(msg), "ERR Unsupported option %s", opt);
        return reply_err(c, msg);
      }
    }
    if (nx || xx || gt || lt) {
      int64_t cur = ar_ttl(core, argv[1].p, argv[1].len);
      if (nx && cur != -2 && cur != -1)
        return reply_int(c, 0); /* a TTL is already set */
      if (xx && (cur == -2 || cur == -1))
        return reply_int(c, 0); /* there is no TTL */
      if (gt && cur != -2 && cur != -1 && cur >= sec)
        return reply_int(c, 0);
      if (lt && cur != -2 && cur != -1 && cur <= sec)
        return reply_int(c, 0);
    }
    int ok = ar_expire(core, argv[1].p, argv[1].len, sec);
    core->ops++;
    if (ok)
      repl_propagate(core, argv, argc);
    return reply_int(c, ok ? 1 : 0);
  }
  if (cmd_eq(cmd, clen, "ttl")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'ttl' command");
    int64_t ttl = ar_ttl(core, argv[1].p, argv[1].len);
    core->ops++;
    return reply_int(c, ttl);
  }
  if (cmd_eq(cmd, clen, "persist")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'persist' command");
    /* ar_expire with 0 clears the TTL — that is what PERSIST does. */
    int ok = ar_expire(core, argv[1].p, argv[1].len, 0);
    core->ops++;
    if (ok)
      repl_propagate(core, argv, argc);
    return reply_int(c, ok ? 1 : 0);
  }
  if (cmd_eq(cmd, clen, "pttl")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'pttl' command");
    int64_t ttl = ar_pttl(core, argv[1].p, argv[1].len);
    core->ops++;
    return reply_int(c, ttl);
  }
  if (cmd_eq(cmd, clen, "pexpire")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'pexpire' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t ms = (int64_t)atoll(nbuf);
    int ok = ar_pexpire(core, argv[1].p, argv[1].len, ms);
    core->ops++;
    if (ok)
      repl_propagate(core, argv, argc);
    return reply_int(c, ok ? 1 : 0);
  }
  if (cmd_eq(cmd, clen, "expireat")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'expireat' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t sec = (int64_t)atoll(nbuf);
    int ok = ar_expireat(core, argv[1].p, argv[1].len, sec);
    core->ops++;
    if (ok)
      repl_propagate(core, argv, argc);
    return reply_int(c, ok ? 1 : 0);
  }
  if (cmd_eq(cmd, clen, "pexpireat")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'pexpireat' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    int64_t ms = (int64_t)atoll(nbuf);
    int ok = ar_pexpireat(core, argv[1].p, argv[1].len, ms);
    core->ops++;
    if (ok)
      repl_propagate(core, argv, argc);
    return reply_int(c, ok ? 1 : 0);
  }
  if (cmd_eq(cmd, clen, "del") || cmd_eq(cmd, clen, "unlink")) {
    /* UNLINK: Redis async delete; single-threaded → DEL-equivalent, return count */
    const char* cname = cmd_eq(cmd, clen, "unlink") ? "unlink" : "del";
    if (argc < 2) {
      char ebuf[80];
      snprintf(ebuf, sizeof(ebuf), "ERR wrong number of arguments for '%s'", cname);
      return reply_err(c, ebuf);
    }
    int64_t n = 0;
    for (int i = 1; i < argc; ++i) {
      if (ar_del_bin(core, argv[i].p, argv[i].len))
        n++;
    }
    if (n > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "append")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'append' command");
    int wt = 0;
    int64_t nlen =
        ar_append(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (nlen < 0)
      return reply_err(c, "ERR OOM");
    repl_propagate(core, argv, argc);
    return reply_int(c, nlen);
  }
  if (cmd_eq(cmd, clen, "strlen")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'strlen' command");
    int wt = 0;
    int64_t n = ar_strlen(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "rename") || cmd_eq(cmd, clen, "renamenx")) {
    int nx = cmd_eq(cmd, clen, "renamenx");
    const char* cname = nx ? "renamenx" : "rename";
    if (argc != 3) {
      char ebuf[80];
      snprintf(ebuf, sizeof(ebuf), "ERR wrong number of arguments for '%s'", cname);
      return reply_err(c, ebuf);
    }
    int rc = ar_rename(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len, nx);
    if (rc == 0)
      return reply_err(c, "ERR no such key");
    if (rc < 0)
      return reply_err(c, "ERR OOM");
    if (nx) {
      /* 2 = dest exists (not renamed); 1 = renamed */
      if (rc == 2)
        return reply_int(c, 0);
      repl_propagate(core, argv, argc);
      return reply_int(c, 1);
    }
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "exists")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'exists' command");
    int64_t n = 0;
    for (int i = 1; i < argc; ++i) {
      if (ar_exists_bin(core, argv[i].p, argv[i].len))
        n++;
    }
    core->ops++;
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "mget")) {
    /* Redis parity: missing OR typed (HASH/LIST/ZSET) → null bulk per slot,
     * not WRONGTYPE on the whole command. */
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'mget' command");
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc - 1);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (int i = 1; i < argc; ++i) {
      const char* v = NULL;
      size_t vl = 0;
      int gr = get_ptr(core, argv[i].p, argv[i].len, &v, &vl);
      if (gr <= 0) {
        if (reply_null_bulk(c) < 0)
          return -1;
      } else {
        if (reply_bulk(c, v, vl) < 0)
          return -1;
      }
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "mset")) {
    if (argc < 3 || ((argc - 1) % 2) != 0)
      return reply_err(c, "ERR wrong number of arguments for 'mset' command");
    for (int i = 1; i + 1 < argc; i += 2) {
      core->ops++;
      core->sets++;
      if (!ar_entry_set(core, argv[i].p, argv[i].len, argv[i + 1].p,
                        argv[i + 1].len))
        return reply_err(c, "ERR OOM");
    }
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "incr")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'incr' command");
    int ok = 0;
    int64_t v = ar_incr(core, argv[1].p, argv[1].len, 1, &ok);
    if (!ok)
      return reply_err(c, "ERR value is not an integer or out of range");
    repl_propagate(core, argv, argc);
    return reply_int(c, v);
  }
  if (cmd_eq(cmd, clen, "decr")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'decr' command");
    int ok = 0;
    int64_t v = ar_incr(core, argv[1].p, argv[1].len, -1, &ok);
    if (!ok)
      return reply_err(c, "ERR value is not an integer or out of range");
    repl_propagate(core, argv, argc);
    return reply_int(c, v);
  }
  if (cmd_eq(cmd, clen, "incrby")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'incrby' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    char* end = NULL;
    long long delta = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int ok = 0;
    int64_t v = ar_incr(core, argv[1].p, argv[1].len, (int64_t)delta, &ok);
    if (!ok)
      return reply_err(c, "ERR value is not an integer or out of range");
    repl_propagate(core, argv, argc);
    return reply_int(c, v);
  }
  if (cmd_eq(cmd, clen, "decrby")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'decrby' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    char* end = NULL;
    long long delta = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int ok = 0;
    int64_t v = ar_incr(core, argv[1].p, argv[1].len, -(int64_t)delta, &ok);
    if (!ok)
      return reply_err(c, "ERR value is not an integer or out of range");
    repl_propagate(core, argv, argc);
    return reply_int(c, v);
  }
  if (cmd_eq(cmd, clen, "dbsize")) {
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'dbsize' command");
    return reply_int(c, (int64_t)ar_dbsize(core));
  }
  if (cmd_eq(cmd, clen, "flushdb") || cmd_eq(cmd, clen, "flushall")) {
    ar_flushdb(core);
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "command")) {
    /* redis-benchmark / some clients probe; reply empty array */
    return wbuf_append(c, "*0\r\n", 4);
  }
  /* Aura-native control plane: EVICT [name] | EVICT samples <n>
   * Policy agents apply swaps via RESP (see docs/aura-native-control.md). */
  if (cmd_eq(cmd, clen, "evict")) {
    if (argc == 1) {
      const char* name = ar_core_evict_name(core);
      return reply_bulk(c, name, strlen(name));
    }
    if (argc == 2) {
      char namebuf[64];
      if (argv[1].len == 0 || argv[1].len >= sizeof(namebuf))
        return reply_err(c, "ERR bad evict (want noop|lru|lfu|ttl_aware|slru|tinylfu)");
      memcpy(namebuf, argv[1].p, argv[1].len);
      namebuf[argv[1].len] = '\0';
      if (!ar_core_set_evict_by_name(core, namebuf))
        return reply_err(c, "ERR bad evict (want noop|lru|lfu|ttl_aware|slru|tinylfu)");
      return reply_ok(c);
    }
    if (argc == 3 && cmd_eq(argv[1].p, argv[1].len, "samples")) {
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR bad samples");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      int n = atoi(nbuf);
      if (!ar_core_set_evict_samples(core, n))
        return reply_err(c, "ERR bad samples");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'evict' command");
  }
  /* Ops — CLIENT LIST / ID / SETNAME / KILL (Redis-ish subset). */
  if (cmd_eq(cmd, clen, "client")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'client' command");
    if (cmd_eq(argv[1].p, argv[1].len, "list")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'client|list'");
      char* out = NULL;
      size_t olen = 0, ocap = 0;
      uint64_t now = ar_now_ms();
      for (int i = 0; i < AR_MAX_CONN; ++i) {
        ArConn* x = &core->conns[i];
        if (!x->in_use)
          continue;
        char flags[8];
        int fn = 0;
        if (x->is_replica)
          flags[fn++] = 'S';
        if (x->is_master_link)
          flags[fn++] = 'M';
        if (x->pubsub_mode)
          flags[fn++] = 'P';
        if (x->in_multi)
          flags[fn++] = 'x';
        if (fn == 0)
          flags[fn++] = 'N';
        flags[fn] = '\0';
        uint64_t age =
            (x->ctime_ms && now >= x->ctime_ms) ? (now - x->ctime_ms) / 1000 : 0;
        uint64_t idle = (x->last_active_ms && now >= x->last_active_ms)
                            ? (now - x->last_active_ms) / 1000
                            : 0;
        char line[384];
        int ln = snprintf(
            line, sizeof(line),
            "id=%llu addr=%s fd=%d name=%s age=%llu idle=%llu flags=%s db=0 "
            "cmd=%s\n",
            (unsigned long long)x->client_id,
            x->peer_addr[0] ? x->peer_addr : "unknown", x->fd,
            x->name[0] ? x->name : "", (unsigned long long)age,
            (unsigned long long)idle, flags,
            x->last_cmd[0] ? x->last_cmd : "");
        if (ln < 0)
          continue;
        if (olen + (size_t)ln + 1 > ocap) {
          size_t ncap = ocap ? ocap * 2 : 1024;
          while (ncap < olen + (size_t)ln + 1)
            ncap *= 2;
          char* np = (char*)realloc(out, ncap);
          if (!np) {
            free(out);
            return reply_err(c, "ERR out of memory");
          }
          out = np;
          ocap = ncap;
        }
        memcpy(out + olen, line, (size_t)ln);
        olen += (size_t)ln;
      }
      int rc = reply_bulk(c, out ? out : "", olen);
      free(out);
      return rc;
    }
    if (cmd_eq(argv[1].p, argv[1].len, "id")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'client|id'");
      return reply_int(c, (int64_t)c->client_id);
    }
    if (cmd_eq(argv[1].p, argv[1].len, "setname")) {
      if (argc != 3)
        return reply_err(c, "ERR wrong number of arguments for 'client|setname'");
      size_t n =
          argv[2].len < sizeof(c->name) - 1 ? argv[2].len : sizeof(c->name) - 1;
      memcpy(c->name, argv[2].p, n);
      c->name[n] = '\0';
      return reply_ok(c);
    }
    if (cmd_eq(argv[1].p, argv[1].len, "getname")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'client|getname'");
      if (!c->name[0])
        return reply_null_bulk(c);
      return reply_bulk(c, c->name, strlen(c->name));
    }
    if (cmd_eq(argv[1].p, argv[1].len, "kill")) {
      /* CLIENT KILL ID <id>  |  CLIENT KILL <addr> */
      if (argc == 3) {
        char addr[64];
        size_t al =
            argv[2].len < sizeof(addr) - 1 ? argv[2].len : sizeof(addr) - 1;
        memcpy(addr, argv[2].p, al);
        addr[al] = '\0';
        int killed = 0;
        for (int i = 0; i < AR_MAX_CONN; ++i) {
          ArConn* x = &core->conns[i];
          if (!x->in_use)
            continue;
          if (strcmp(x->peer_addr, addr) == 0) {
            if (x == c)
              c->should_close = 1;
            else
              conn_close(core, x);
            killed = 1;
            break;
          }
        }
        if (!killed)
          return reply_err(c, "ERR No such client");
        return reply_ok(c);
      }
      if (argc == 4 && cmd_eq(argv[2].p, argv[2].len, "id")) {
        char idbuf[32];
        size_t il =
            argv[3].len < sizeof(idbuf) - 1 ? argv[3].len : sizeof(idbuf) - 1;
        memcpy(idbuf, argv[3].p, il);
        idbuf[il] = '\0';
        uint64_t want = strtoull(idbuf, NULL, 10);
        int killed = 0;
        for (int i = 0; i < AR_MAX_CONN; ++i) {
          ArConn* x = &core->conns[i];
          if (!x->in_use)
            continue;
          if (x->client_id == want) {
            if (x == c)
              c->should_close = 1;
            else
              conn_close(core, x);
            killed = 1;
            break;
          }
        }
        if (!killed)
          return reply_err(c, "ERR No such client");
        return reply_ok(c);
      }
      return reply_err(c, "ERR syntax error");
    }
    return reply_err(c, "ERR Unknown subcommand or wrong number of arguments "
                        "for 'client'");
  }

  /* P1.1 — CONFIG GET/SET (+ REWRITE persist). */
  if (cmd_eq(cmd, clen, "config")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'config' command");
    if (cmd_eq(argv[1].p, argv[1].len, "get")) {
      if (argc != 3)
        return reply_err(c, "ERR wrong number of arguments for 'config|get'");
      char pat[64];
      size_t pl = argv[2].len < sizeof(pat) - 1 ? argv[2].len : sizeof(pat) - 1;
      memcpy(pat, argv[2].p, pl);
      pat[pl] = '\0';
      /* Collect matching pairs into temp buffer as RESP array */
      char pairs[2048];
      int pn = 0;
      int nitems = 0;
      char tmp[256];
#define AR_CFG_ADD(name, valfmt, ...)                                          \
  do {                                                                         \
    int match = (strcmp(pat, "*") == 0) || (strcmp(pat, name) == 0);             \
    if (match) {                                                               \
      int kn = snprintf(tmp, sizeof(tmp), "$%zu\r\n%s\r\n", strlen(name), name); \
      if (kn > 0 && pn + kn < (int)sizeof(pairs)) {                            \
        memcpy(pairs + pn, tmp, (size_t)kn);                                   \
        pn += kn;                                                              \
      }                                                                        \
      int vn = snprintf(tmp, sizeof(tmp), valfmt, __VA_ARGS__);                \
      if (vn >= 0) {                                                            \
        char bulk[320];                                                        \
        int bn = snprintf(bulk, sizeof(bulk), "$%d\r\n%.*s\r\n", vn, vn, tmp);  \
        if (bn > 0 && pn + bn < (int)sizeof(pairs)) {                          \
          memcpy(pairs + pn, bulk, (size_t)bn);                                \
          pn += bn;                                                            \
          nitems += 2;                                                         \
        }                                                                      \
      }                                                                        \
    }                                                                          \
  } while (0)
      {
        char vbuf[64];
        snprintf(vbuf, sizeof(vbuf), "%llu",
                 (unsigned long long)ar_core_maxmemory(core));
        AR_CFG_ADD("maxmemory", "%s", vbuf);
      }
      AR_CFG_ADD("requirepass", "%s",
                 (core->requirepass && core->requirepass[0]) ? core->requirepass
                                                             : "");
      AR_CFG_ADD("protected-mode", "%s",
                 core->protected_mode ? "yes" : "no");
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", ar_core_evict_samples(core));
        AR_CFG_ADD("evict-samples", "%s", vbuf);
      }
      AR_CFG_ADD("bind", "%s",
                 core->bind_addr[0] ? core->bind_addr : "127.0.0.1");
      /* No periodic RDB schedule and no AOF — report what the server does. */
      AR_CFG_ADD("save", "%s", "");
      AR_CFG_ADD("appendonly", "%s", "no");
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", core->maxclients);
        AR_CFG_ADD("maxclients", "%s", vbuf);
      }
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", core->timeout_sec);
        AR_CFG_ADD("timeout", "%s", vbuf);
      }
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", core->tcp_backlog);
        AR_CFG_ADD("tcp-backlog", "%s", vbuf);
      }
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", core->slowlog_slower_than_us);
        AR_CFG_ADD("slowlog-log-slower-than", "%s", vbuf);
        snprintf(vbuf, sizeof(vbuf), "%d", core->slowlog_max_len);
        AR_CFG_ADD("slowlog-max-len", "%s", vbuf);
      }
      AR_CFG_ADD("dir", "%s", ar_core_rdb_dir(core));
      AR_CFG_ADD("dbfilename", "%s", ar_core_rdb_filename(core));
      AR_CFG_ADD("shadow-policy", "%s", ar_core_shadow_policy(core));
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", ar_core_shadow_sample_pct(core));
        AR_CFG_ADD("shadow-sample-pct", "%s", vbuf);
      }
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", ar_core_hot_soft_cap_pct(core));
        AR_CFG_ADD("hot-soft-cap-pct", "%s", vbuf);
      }
      {
        char vbuf[32];
        snprintf(vbuf, sizeof(vbuf), "%d", ar_core_hot_soft_cap_min(core));
        AR_CFG_ADD("hot-soft-cap-min", "%s", vbuf);
      }
      AR_CFG_ADD("hot-promote-on-get", "%s",
                 ar_core_hot_promote_on_get(core) ? "yes" : "no");
      AR_CFG_ADD("config-file", "%s",
                 core->config_path[0] ? core->config_path : "");
#undef AR_CFG_ADD
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", nitems);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
        return -1;
      if (pn > 0 && wbuf_append(c, pairs, (size_t)pn) < 0)
        return -1;
      return 0;
    }
    if (cmd_eq(argv[1].p, argv[1].len, "set")) {
      if (argc != 4)
        return reply_err(c, "ERR wrong number of arguments for 'config|set'");
      char key[64], val[256];
      size_t kl = argv[2].len < sizeof(key) - 1 ? argv[2].len : sizeof(key) - 1;
      size_t vl = argv[3].len < sizeof(val) - 1 ? argv[3].len : sizeof(val) - 1;
      memcpy(key, argv[2].p, kl);
      key[kl] = '\0';
      memcpy(val, argv[3].p, vl);
      val[vl] = '\0';
      /* case-insensitive key match via cmd_eq */
      if (cmd_eq(argv[2].p, argv[2].len, "maxmemory")) {
        uint64_t m = strtoull(val, NULL, 10);
        ar_core_set_maxmemory(core, m);
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "requirepass")) {
        if (!ar_core_set_requirepass(core, val))
          return reply_err(c, "ERR config set requirepass");
        /* Existing connections keep auth state; new ones need AUTH if set */
        if (core->config_path[0]) {
          fprintf(stderr,
                  "aura-redis: WARN config: requirepass stored in cleartext in %s "
                  "(protect file mode/ownership)\n",
                  core->config_path);
          fflush(stderr);
        }
        if (!val[0] && core->protected_mode == 0 &&
            core->bind_addr[0] && strcmp(core->bind_addr, "127.0.0.1") != 0 &&
            strcmp(core->bind_addr, "::1") != 0) {
          fprintf(stderr,
                  "aura-redis: WARN security: empty requirepass + protected-mode no "
                  "+ non-loopback bind (%s)\n",
                  core->bind_addr);
          fflush(stderr);
        }
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "protected-mode")) {
        int on = !(strcmp(val, "no") == 0 || strcmp(val, "0") == 0 ||
                   strcmp(val, "false") == 0);
        ar_core_set_protected_mode(core, on);
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "evict-samples") ||
          cmd_eq(argv[2].p, argv[2].len, "samples")) {
        int n = atoi(val);
        if (!ar_core_set_evict_samples(core, n))
          return reply_err(c, "ERR config set evict-samples");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "maxclients")) {
        int n = atoi(val);
        if (!ar_core_set_maxclients(core, n))
          return reply_err(c, "ERR config set maxclients");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "timeout")) {
        int n = atoi(val);
        if (!ar_core_set_timeout(core, n))
          return reply_err(c, "ERR config set timeout");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "tcp-backlog")) {
        int n = atoi(val);
        if (!ar_core_set_tcp_backlog(core, n))
          return reply_err(c, "ERR config set tcp-backlog");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "slowlog-log-slower-than")) {
        int n = atoi(val);
        if (!ar_core_set_slowlog_slower_than(core, n))
          return reply_err(c, "ERR config set slowlog-log-slower-than");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "slowlog-max-len")) {
        int n = atoi(val);
        if (n < 0)
          n = 0;
        if (n > AR_SLOWLOG_MAX)
          n = AR_SLOWLOG_MAX;
        core->slowlog_max_len = n;
        if (core->slowlog_len > n)
          core->slowlog_len = n;
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "dir")) {
        if (!ar_core_set_rdb_dir(core, val))
          return reply_err(c, "ERR config set dir");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "dbfilename")) {
        if (!ar_core_set_rdb_filename(core, val))
          return reply_err(c, "ERR config set dbfilename");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "shadow-policy")) {
        if (!ar_core_set_shadow_policy(core, val))
          return reply_err(c, "ERR config set shadow-policy");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "shadow-sample-pct")) {
        int n = atoi(val);
        if (!ar_core_set_shadow_sample_pct(core, n))
          return reply_err(c, "ERR config set shadow-sample-pct");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "hot-soft-cap-pct")) {
        int n = atoi(val);
        if (!ar_core_set_hot_soft_cap_pct(core, n))
          return reply_err(c, "ERR config set hot-soft-cap-pct");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "hot-soft-cap-min")) {
        int n = atoi(val);
        if (!ar_core_set_hot_soft_cap_min(core, n))
          return reply_err(c, "ERR config set hot-soft-cap-min");
        return config_set_ok(core, c);
      }
      if (cmd_eq(argv[2].p, argv[2].len, "hot-promote-on-get")) {
        int on = !(strcmp(val, "no") == 0 || strcmp(val, "0") == 0 ||
                   strcmp(val, "false") == 0);
        if (!ar_core_set_hot_promote_on_get(core, on))
          return reply_err(c, "ERR config set hot-promote-on-get");
        return config_set_ok(core, c);
      }
      return reply_err(c, "ERR Unknown option or number of arguments for CONFIG "
                          "SET");
    }
    if (cmd_eq(argv[1].p, argv[1].len, "rewrite")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'config|rewrite'");
      if (!core->config_path[0])
        return reply_err(c, "ERR CONFIG REWRITE disabled (empty config-file; "
                            "set --config / AURA_REDIS_CONFIG)");
      if (!ar_config_rewrite(core))
        return reply_err(c, "ERR CONFIG REWRITE failed");
      return reply_ok(c);
    }
    return reply_err(c, "ERR CONFIG subcommand must be GET, SET or REWRITE");
  }

  /* INFO — Redis-ish sections; keep flat metric keys for policy_agent (P0.6). */
  if (cmd_eq(cmd, clen, "info")) {
    char hints[160];
    ar_core_policy_hints(core, hints, sizeof(hints));
    int connected_slaves_count = core->nreplicas;
    char buf[6144];
    int n = snprintf(
        buf, sizeof(buf),
        "# Server\n"
        "aura_redis_version:0.1\n"
        "tcp_port:%d\n"
        "tls_port:%d\n"
        "tls_enabled:%s\n"
        "binding:%s\n"
        "protected_mode:%s\n"
        "requirepass:%s\n"
        "role:%s\n"
        "master_host:%s\n"
        "master_port:%d\n"
        "connected_slaves:%d\n"
        "# Clients\n"
        "connected_clients:%d\n"
        "maxclients:%d\n"
        "timeout:%d\n"
        "tcp_backlog:%d\n"
        "# Memory\n"
        "used_memory:%llu\n"
        "maxmemory:%llu\n"
        "# Stats\n"
        "ops:%llu\n"
        "cmd_lt_1ms:%llu\n"
        "cmd_lt_10ms:%llu\n"
        "cmd_lt_100ms:%llu\n"
        "cmd_ge_100ms:%llu\n"
        "cmd_avg_us:%llu\n"
        "slowlog_count:%llu\n"
        "slowlog_log_slower_than:%d\n"
        "gets:%llu\n"
        "sets:%llu\n"
        "hits:%llu\n"
        "misses:%llu\n"
        "evicted:%llu\n"
        "expired:%llu\n"
        "# Keyspace\n"
        "keys:%llu\n"
        "keys_with_ttl:%llu\n"
        "avg_ttl_ms:%llu\n"
        "# Persistence\n"
        "loading:%d\n"
        "aof_enabled:0\n"
        "rdb_bgsave_in_progress:%d\n"
        "rdb_last_save_time:%llu\n"
        "rdb_last_bgsave_status:%s\n"
        "dir:%s\n"
        "dbfilename:%s\n"
        "aura_rdb:2\n"
        "# Aura\n"
        "evict:%s\n"
        "layout:%s\n"
        "samples:%d\n"
        "pinned:%llu\n"
        "plugin:%d\n"
        "plugin_reloads:%llu\n"
        "layout_gen:%llu\n"
        "hot_keys:%llu\n"
        "cold_keys:%llu\n"
        "policy_hints:%s\n"
        "keys_string:%llu\n"
        "keys_hash:%llu\n"
        "keys_list:%llu\n"
        "keys_zset:%llu\n"
        "keys_set:%llu\n"
        "mem_string:%llu\n"
        "mem_hash:%llu\n"
        "mem_list:%llu\n"
        "mem_zset:%llu\n"
        "mem_set:%llu\n"
        "bigkey_bytes:%llu\n"
        "bigkey_type:%s\n"
        "hot_soft_cap_pct:%d\n"
        "hot_soft_cap_min:%d\n"
        "hot_promote_on_get:%s\n"
        "hot_soft_cap:%llu\n"
        "shadow_policy:%s\n"
        "shadow_sample_pct:%d\n"
        "shadow_samples:%llu\n"
        "shadow_hits:%llu\n"
        "shadow_misses:%llu\n"
        "shadow_diverges:%llu\n"
        "explain_mid:%s\n"
        "explain_reason:%s\n"
        "explain_op:%s\n"
        "explain_evict:%s\n"
        "explain_layout:%s\n"
        "explain:%s\n"
        "unique_sets:%llu\n"
        "repl_slot_scans:%llu\n",
        core->tcp_port,
        core->tls_port,
        core->tls_listen_fd >= 0 ? "yes" : "no",
        core->bind_addr[0] ? core->bind_addr : "127.0.0.1",
        core->protected_mode ? "yes" : "no",
        (core->requirepass && core->requirepass[0]) ? "yes" : "no",
        core->repl_readonly ? "slave" : "master",
        core->master_host[0] ? core->master_host : "",
        core->master_port,
        connected_slaves_count,
        connected_clients(core),
        core->maxclients,
        core->timeout_sec,
        core->tcp_backlog,
        (unsigned long long)ar_core_used_memory(core),
        (unsigned long long)ar_core_maxmemory(core),
        (unsigned long long)ar_metric_ops(core),
        (unsigned long long)core->cmd_lt_1ms,
        (unsigned long long)core->cmd_lt_10ms,
        (unsigned long long)core->cmd_lt_100ms,
        (unsigned long long)core->cmd_ge_100ms,
        (unsigned long long)(core->cmd_latency_samples
                                 ? core->cmd_latency_sum_us / core->cmd_latency_samples
                                 : 0),
        (unsigned long long)core->slowlog_count,
        core->slowlog_slower_than_us,
        (unsigned long long)ar_metric_gets(core),
        (unsigned long long)ar_metric_sets(core),
        (unsigned long long)ar_metric_hits(core),
        (unsigned long long)ar_metric_misses(core),
        (unsigned long long)ar_metric_evicted(core),
        (unsigned long long)ar_metric_expired(core),
        (unsigned long long)ar_core_nkeys(core),
        (unsigned long long)ar_core_keys_with_ttl(core),
        (unsigned long long)ar_core_avg_ttl_ms(core),
        core->rdb_loading ? 1 : 0,
        core->rdb_bgsave_pid > 0 ? 1 : 0,
        (unsigned long long)core->rdb_last_save_time,
        core->rdb_last_bgsave_ok ? "ok" : "err",
        ar_core_rdb_dir(core),
        ar_core_rdb_filename(core),
        ar_core_evict_name(core),
        ar_core_layout_name(core),
        ar_core_evict_samples(core),
        (unsigned long long)ar_core_pinned_keys(core),
        ar_core_has_evict_plugin(core),
        (unsigned long long)ar_metric_plugin_reloads(core),
        (unsigned long long)ar_core_layout_gen(core),
        (unsigned long long)ar_core_hot_keys(core),
        (unsigned long long)ar_core_cold_keys(core),
        hints,
        (unsigned long long)ar_core_type_keys(core, 0),
        (unsigned long long)ar_core_type_keys(core, 1),
        (unsigned long long)ar_core_type_keys(core, 2),
        (unsigned long long)ar_core_type_keys(core, 3),
        (unsigned long long)ar_core_type_keys(core, 4),
        (unsigned long long)ar_core_type_bytes(core, 0),
        (unsigned long long)ar_core_type_bytes(core, 1),
        (unsigned long long)ar_core_type_bytes(core, 2),
        (unsigned long long)ar_core_type_bytes(core, 3),
        (unsigned long long)ar_core_type_bytes(core, 4),
        (unsigned long long)ar_core_bigkey_bytes(core),
        ar_core_bigkey_type_name(core),
        ar_core_hot_soft_cap_pct(core),
        ar_core_hot_soft_cap_min(core),
        ar_core_hot_promote_on_get(core) ? "yes" : "no",
        (unsigned long long)ar_core_hot_soft_cap(core),
        ar_core_shadow_policy(core),
        ar_core_shadow_sample_pct(core),
        (unsigned long long)ar_core_shadow_samples(core),
        (unsigned long long)ar_core_shadow_hits(core),
        (unsigned long long)ar_core_shadow_misses(core),
        (unsigned long long)ar_core_shadow_diverges(core),
        ar_core_explain_mid(core),
        ar_core_explain_reason(core),
        ar_core_explain_op(core),
        ar_core_explain_evict(core),
        ar_core_explain_layout(core),
        ar_core_explain_join(core),
        (unsigned long long)ar_core_unique_sets(core),
        (unsigned long long)core->repl_slot_scans);
    if (n < 0)
      return reply_err(c, "ERR info");
    return reply_bulk(c, buf, (size_t)n);
  }

  /* A10: SHADOW [policy <name>|sample-pct <n>|reset|diverge] — best-effort A/B */
  if (cmd_eq(cmd, clen, "shadow")) {
    if (argc == 1) {
      char buf[512];
      int n = snprintf(
          buf, sizeof(buf),
          "policy:%s sample_pct:%d samples:%llu hits:%llu misses:%llu "
          "diverges:%llu\n",
          ar_core_shadow_policy(core), ar_core_shadow_sample_pct(core),
          (unsigned long long)ar_core_shadow_samples(core),
          (unsigned long long)ar_core_shadow_hits(core),
          (unsigned long long)ar_core_shadow_misses(core),
          (unsigned long long)ar_core_shadow_diverges(core));
      if (n < 0)
        return reply_err(c, "ERR shadow");
      return reply_bulk(c, buf, (size_t)n);
    }
    if (argc == 2 && cmd_eq(argv[1].p, argv[1].len, "reset")) {
      ar_core_shadow_reset(core);
      return reply_ok(c);
    }
    if (argc == 2 && cmd_eq(argv[1].p, argv[1].len, "diverge")) {
      ar_core_shadow_note_diverge(core);
      return reply_ok(c);
    }
    if (argc == 3 && cmd_eq(argv[1].p, argv[1].len, "policy")) {
      char namebuf[64];
      if (argv[2].len >= sizeof(namebuf))
        return reply_err(c, "ERR bad shadow policy");
      memcpy(namebuf, argv[2].p, argv[2].len);
      namebuf[argv[2].len] = '\0';
      if (!ar_core_set_shadow_policy(core, namebuf))
        return reply_err(c, "ERR bad shadow policy");
      return reply_ok(c);
    }
    if (argc == 3 && (cmd_eq(argv[1].p, argv[1].len, "sample-pct") ||
                      cmd_eq(argv[1].p, argv[1].len, "sample_pct"))) {
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR bad sample-pct");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      if (!ar_core_set_shadow_sample_pct(core, atoi(nbuf)))
        return reply_err(c, "ERR bad sample-pct");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'shadow' command");
  }
  /* A9: HOTCOLD [soft-cap-pct <n>|soft-cap-min <n>|promote-on-get <yes|no>] */
  if (cmd_eq(cmd, clen, "hotcold") || cmd_eq(cmd, clen, "hot_cold")) {
    if (argc == 1) {
      char buf[320];
      int n = snprintf(
          buf, sizeof(buf),
          "soft_cap_pct:%d soft_cap_min:%d promote_on_get:%s soft_cap:%llu "
          "hot_keys:%llu cold_keys:%llu demotions:%llu promotions:%llu\n",
          ar_core_hot_soft_cap_pct(core), ar_core_hot_soft_cap_min(core),
          ar_core_hot_promote_on_get(core) ? "yes" : "no",
          (unsigned long long)ar_core_hot_soft_cap(core),
          (unsigned long long)ar_core_hot_keys(core),
          (unsigned long long)ar_core_cold_keys(core),
          (unsigned long long)ar_metric_demotions(core),
          (unsigned long long)ar_metric_promotions(core));
      if (n < 0)
        return reply_err(c, "ERR hotcold");
      return reply_bulk(c, buf, (size_t)n);
    }
    if (argc == 3 && (cmd_eq(argv[1].p, argv[1].len, "soft-cap-pct") ||
                      cmd_eq(argv[1].p, argv[1].len, "soft_cap_pct"))) {
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR bad soft-cap-pct");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      if (!ar_core_set_hot_soft_cap_pct(core, atoi(nbuf)))
        return reply_err(c, "ERR bad soft-cap-pct");
      return reply_ok(c);
    }
    if (argc == 3 && (cmd_eq(argv[1].p, argv[1].len, "soft-cap-min") ||
                      cmd_eq(argv[1].p, argv[1].len, "soft_cap_min"))) {
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR bad soft-cap-min");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      if (!ar_core_set_hot_soft_cap_min(core, atoi(nbuf)))
        return reply_err(c, "ERR bad soft-cap-min");
      return reply_ok(c);
    }
    if (argc == 3 && (cmd_eq(argv[1].p, argv[1].len, "promote-on-get") ||
                      cmd_eq(argv[1].p, argv[1].len, "promote_on_get"))) {
      char vbuf[16];
      if (argv[2].len >= sizeof(vbuf))
        return reply_err(c, "ERR bad promote-on-get");
      memcpy(vbuf, argv[2].p, argv[2].len);
      vbuf[argv[2].len] = '\0';
      int on = !(strcmp(vbuf, "no") == 0 || strcmp(vbuf, "0") == 0 ||
                 strcmp(vbuf, "false") == 0);
      if (!ar_core_set_hot_promote_on_get(core, on))
        return reply_err(c, "ERR bad promote-on-get");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'hotcold' command");
  }
  /* M12: POLICY prefix profile | POLICY (list hints) */
  if (cmd_eq(cmd, clen, "policy")) {
    /* A17: POLICY EXPLAIN [mid reason op evict layout] | POLICY EXPLAIN (get) */
    if (argc >= 2 && cmd_eq(argv[1].p, argv[1].len, "explain")) {
      if (argc == 2) {
        const char* j = ar_core_explain_join(core);
        return reply_bulk(c, j, strlen(j));
      }
      if (argc >= 7) {
        char mid[32], reason[64], op[32], ev[16], ly[16];
        size_t n;
        n = argv[2].len < sizeof(mid) - 1 ? argv[2].len : sizeof(mid) - 1;
        memcpy(mid, argv[2].p, n); mid[n] = '\0';
        n = argv[3].len < sizeof(reason) - 1 ? argv[3].len : sizeof(reason) - 1;
        memcpy(reason, argv[3].p, n); reason[n] = '\0';
        n = argv[4].len < sizeof(op) - 1 ? argv[4].len : sizeof(op) - 1;
        memcpy(op, argv[4].p, n); op[n] = '\0';
        n = argv[5].len < sizeof(ev) - 1 ? argv[5].len : sizeof(ev) - 1;
        memcpy(ev, argv[5].p, n); ev[n] = '\0';
        n = argv[6].len < sizeof(ly) - 1 ? argv[6].len : sizeof(ly) - 1;
        memcpy(ly, argv[6].p, n); ly[n] = '\0';
        if (!ar_core_set_explain(core, mid, reason, op, ev, ly))
          return reply_err(c, "ERR explain");
        return reply_ok(c);
      }
      return reply_err(c, "ERR wrong number of arguments for 'policy explain'");
    }
    /* placeholder */
    if (argc == 1) {
      char hints[160];
      int hn = ar_core_policy_hints(core, hints, sizeof(hints));
      return reply_bulk(c, hints, (size_t)(hn < 0 ? 0 : hn));
    }
    if (argc == 3) {
      char pfx[16], prof[32];
      size_t pl = argv[1].len < sizeof(pfx) - 1 ? argv[1].len : sizeof(pfx) - 1;
      size_t rl = argv[2].len < sizeof(prof) - 1 ? argv[2].len : sizeof(prof) - 1;
      memcpy(pfx, argv[1].p, pl);
      pfx[pl] = '\0';
      memcpy(prof, argv[2].p, rl);
      prof[rl] = '\0';
      if (!ar_core_policy_set(core, pfx, prof))
        return reply_err(c, "ERR policy");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'policy' command");
  }
  /* MVP M4: PIN key | UNPIN key | PIN (list) */
  if (cmd_eq(cmd, clen, "pin")) {
    if (argc == 1) {
      char* keys[256];
      size_t n = ar_core_list_pinned(core, keys, 256);
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", n);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
        for (size_t i = 0; i < n; ++i)
          ar_free(keys[i]);
        return -1;
      }
      for (size_t i = 0; i < n; ++i) {
        size_t kl = strlen(keys[i]);
        if (reply_bulk(c, keys[i], kl) < 0) {
          for (size_t j = i; j < n; ++j)
            ar_free(keys[j]);
          return -1;
        }
        ar_free(keys[i]);
      }
      return 0;
    }
    if (argc == 2) {
      if (!ar_core_pin(core, argv[1].p, argv[1].len))
        return reply_err(c, "ERR pin failed (missing key?)");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'pin' command");
  }
  if (cmd_eq(cmd, clen, "unpin")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'unpin' command");
    if (!ar_core_unpin(core, argv[1].p, argv[1].len))
      return reply_int(c, 0);
    return reply_int(c, 1);
  }
  /* Iteration 8: LAYOUT [name] — query or migrate dict layout (quiescent). */
  if (cmd_eq(cmd, clen, "layout")) {
    if (argc == 1) {
      const char* name = ar_core_layout_name(core);
      char buf[128];
      int n = snprintf(buf, sizeof(buf),
                       "%s gen=%llu hot=%llu cold=%llu promo=%llu demo=%llu",
                       name, (unsigned long long)ar_core_layout_gen(core),
                       (unsigned long long)ar_core_hot_keys(core),
                       (unsigned long long)ar_core_cold_keys(core),
                       (unsigned long long)ar_metric_promotions(core),
                       (unsigned long long)ar_metric_demotions(core));
      if (n < 0)
        return reply_err(c, "ERR layout status");
      return reply_bulk(c, buf, (size_t)n);
    }
    if (argc == 2) {
      char namebuf[64];
      if (argv[1].len == 0 || argv[1].len >= sizeof(namebuf))
        return reply_err(c, "ERR bad layout (want flat|hot_cold)");
      memcpy(namebuf, argv[1].p, argv[1].len);
      namebuf[argv[1].len] = '\0';
      if (!ar_core_set_layout(core, namebuf))
        return reply_err(c, "ERR bad layout (want flat|hot_cold)");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'layout' command");
  }
  /* Iteration 7 stretch: PLUGIN [path] — query or live-reload eviction .so
   * without dropping the listen socket (swap between commands). */
  if (cmd_eq(cmd, clen, "plugin")) {
    if (argc == 1) {
      const char* name = ar_core_evict_name(core);
      char buf[192];
      int n = snprintf(buf, sizeof(buf),
                       "%s plugin=%d reloads=%llu",
                       name,
                       ar_core_has_evict_plugin(core),
                       (unsigned long long)ar_metric_plugin_reloads(core));
      if (n < 0)
        return reply_err(c, "ERR plugin status");
      return reply_bulk(c, buf, (size_t)n);
    }
    if (argc == 2) {
      char pathbuf[1024];
      if (argv[1].len == 0 || argv[1].len >= sizeof(pathbuf))
        return reply_err(c, "ERR bad plugin path");
      memcpy(pathbuf, argv[1].p, argv[1].len);
      pathbuf[argv[1].len] = '\0';
      {
        /* Sandbox / Aura-native profile: refuse .so escape hatch. */
        const char* deny = getenv("AURA_REDIS_DENY_PLUGIN");
        if (deny && deny[0] && strcmp(deny, "0") != 0 &&
            strcmp(deny, "false") != 0 && strcmp(deny, "off") != 0 &&
            strcmp(deny, "FALSE") != 0 && strcmp(deny, "OFF") != 0)
          return reply_err(c, "ERR PLUGIN denied (AURA_REDIS_DENY_PLUGIN; Aura-native path)");
      }
      if (!ar_core_load_evict_plugin(core, pathbuf))
        return reply_err(c, "ERR plugin load failed");
      return reply_ok(c);
    }
    return reply_err(c, "ERR wrong number of arguments for 'plugin' command");
  }



  /* ---- P3.16c ZSET (sorted array, O(n) insert) ---- */
  if (cmd_eq(cmd, clen, "zadd")) {
    if (argc < 4 || ((argc - 2) % 2) != 0)
      return reply_err(c, "ERR wrong number of arguments for 'zadd' command");
    int np = (argc - 2) / 2;
    if (np > 64)
      return reply_err(c, "ERR too many members");
    double scores[64];
    const char* members[64];
    size_t mlens[64];
    for (int i = 0; i < np; ++i) {
      if (!parse_double(argv[2 + 2 * i].p, argv[2 + 2 * i].len, &scores[i]))
        return reply_err(c, "ERR value is not a valid float");
      members[i] = argv[3 + 2 * i].p;
      mlens[i] = argv[3 + 2 * i].len;
    }
    int wt = 0;
    int added = ar_zset_zadd(core, argv[1].p, argv[1].len, np, scores, members,
                             mlens, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (added == -2)
      return reply_err(c, "ERR zset max members exceeded (Tier-2 sorted-array cap)");
    if (added < 0)
      return reply_err(c, "ERR zadd failed");
    repl_propagate(core, argv, argc);
    return reply_int(c, added);
  }
  if (cmd_eq(cmd, clen, "zscore")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'zscore' command");
    int wt = 0;
    size_t ol = 0;
    char* v = ar_zset_zscore(core, argv[1].p, argv[1].len, argv[2].p,
                             argv[2].len, &ol, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!v)
      return reply_null_bulk(c);
    int rc = reply_bulk(c, v, ol);
    free(v);
    return rc;
  }
  if (cmd_eq(cmd, clen, "zrem")) {
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'zrem' command");
    int nm = argc - 2;
    if (nm > 64)
      return reply_err(c, "ERR too many members");
    const char* members[64];
    size_t mlens[64];
    for (int i = 0; i < nm; ++i) {
      members[i] = argv[2 + i].p;
      mlens[i] = argv[2 + i].len;
    }
    int wt = 0;
    int rem = ar_zset_zrem(core, argv[1].p, argv[1].len, nm, members, mlens, &wt);
    if (wt || rem < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rem > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, rem);
  }
  if (cmd_eq(cmd, clen, "zcard")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'zcard' command");
    int wt = 0;
    int64_t n = ar_zset_zcard(core, argv[1].p, argv[1].len, &wt);
    if (wt || n < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "zpopmin") || cmd_eq(cmd, clen, "zpopmax")) {
    int from_min = cmd_eq(cmd, clen, "zpopmin");
    if (argc < 2 || argc > 3)
      return reply_err(c, "ERR wrong number of arguments for 'zpopmin' command");
    int count = 1;
    if (argc == 3) {
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR value is out of range, must be positive");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      char* end = NULL;
      long long v = strtoll(nbuf, &end, 10);
      if (end == nbuf || *end != '\0' || v < 0)
        return reply_err(c, "ERR value is out of range, must be positive");
      if (v == 0) {
        /* Redis 7+: a count of 0 pops nothing and replies with an empty array. */
        return wbuf_append(c, "*0\r\n", 4);
      }
      if (v > 1024)
        v = 1024;
      count = (int)v;
    }
    int wt = 0;
    char** vals = NULL;
    size_t* lens = NULL;
    double* scores = NULL;
    int popped = ar_zset_zpop(core, argv[1].p, argv[1].len, count, from_min,
                               &vals, &lens, &scores, &wt);
    if (wt || popped < 0) {
      free(vals);
      free(lens);
      free(scores);
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    /* Redis replies with a flat [member, score, member, score, ...] array. */
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", popped * 2);
    int rc = 0;
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      rc = -1;
    } else {
      for (int i = 0; i < popped; ++i) {
        char sbuf[64];
        int sn = snprintf(sbuf, sizeof(sbuf), "%.17g", scores[i]);
        if (reply_bulk(c, vals[i], lens[i]) < 0 ||
            sn < 0 || reply_bulk(c, sbuf, (size_t)sn) < 0) {
          rc = -1;
          break;
        }
      }
    }
    for (int i = 0; i < popped; ++i)
      free(vals[i]);
    free(vals);
    free(lens);
    free(scores);
    if (rc == 0 && popped > 0)
      repl_propagate(core, argv, argc);
    return rc;
  }
  if (cmd_eq(cmd, clen, "zrange")) {
    if (argc < 4 || argc > 5)
      return reply_err(c, "ERR wrong number of arguments for 'zrange' command");
    int withscores = 0;
    if (argc == 5) {
      if (!cmd_eq(argv[4].p, argv[4].len, "withscores"))
        return reply_err(c, "ERR syntax error");
      withscores = 1;
    }
    char nbuf[32];
    long long start, stop;
    char* end = NULL;
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf) ||
        argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    start = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[3].p, argv[3].len);
    nbuf[argv[3].len] = '\0';
    end = NULL;
    stop = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!z || z->len == 0)
      return wbuf_append(c, "*0\r\n", 4);
    int64_t len = (int64_t)z->len;
    if (start < 0)
      start = len + start;
    if (stop < 0)
      stop = len + stop;
    if (start < 0)
      start = 0;
    if (stop >= len)
      stop = len - 1;
    if (start > stop || start >= len)
      return wbuf_append(c, "*0\r\n", 4);
    int nmem = (int)(stop - start + 1);
    int n = withscores ? nmem * 2 : nmem;
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (int64_t i = start; i <= stop; ++i) {
      if (reply_bulk(c, z->arr[i].member, z->arr[i].mlen) < 0)
        return -1;
      if (withscores) {
        char sbuf[64];
        int sn = snprintf(sbuf, sizeof(sbuf), "%.17g", z->arr[i].score);
        if (sn < 0 || reply_bulk(c, sbuf, (size_t)sn) < 0)
          return -1;
      }
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "zrangebyscore")) {
    if (argc < 4)
      return reply_err(c, "ERR wrong number of arguments for 'zrangebyscore' command");
    double minv, maxv;
    int minex = 0, maxex = 0;
    if (!parse_score_bound(argv[2].p, argv[2].len, &minv, &minex) ||
        !parse_score_bound(argv[3].p, argv[3].len, &maxv, &maxex))
      return reply_err(c, "ERR min or max is not a float");
    int withscores = 0;
    int64_t lim_off = 0, lim_cnt = -1;
    for (int ai = 4; ai < argc; ++ai) {
      if (cmd_eq(argv[ai].p, argv[ai].len, "withscores")) {
        withscores = 1;
      } else if (cmd_eq(argv[ai].p, argv[ai].len, "limit")) {
        if (ai + 2 >= argc)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        char* end = NULL;
        if (argv[ai + 1].len >= sizeof(nbuf) || argv[ai + 2].len >= sizeof(nbuf))
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[ai + 1].p, argv[ai + 1].len);
        nbuf[argv[ai + 1].len] = '\0';
        lim_off = strtoll(nbuf, &end, 10);
        if (end == nbuf || *end != '\0')
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[ai + 2].p, argv[ai + 2].len);
        nbuf[argv[ai + 2].len] = '\0';
        end = NULL;
        lim_cnt = strtoll(nbuf, &end, 10);
        if (end == nbuf || *end != '\0')
          return reply_err(c, "ERR value is not an integer or out of range");
        ai += 2;
      } else {
        return reply_err(c, "ERR syntax error");
      }
    }
    int wt = 0;
    ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!z || z->len == 0)
      return wbuf_append(c, "*0\r\n", 4);
    /* collect matching indices */
    size_t match[AR_ZSET_RANGE_MATCH_CAP];
    int nm = 0;
    for (size_t i = 0; i < z->len && nm < AR_ZSET_RANGE_MATCH_CAP; ++i) {
      double sc = z->arr[i].score;
      if (sc < minv || sc > maxv)
        continue;
      if (minex && sc == minv)
        continue;
      if (maxex && sc == maxv)
        continue;
      match[nm++] = i;
    }
    int skip = (int)lim_off;
    if (skip < 0)
      skip = 0;
    int take = (lim_cnt < 0) ? nm : (int)lim_cnt;
    if (skip > nm)
      skip = nm;
    int outn = nm - skip;
    if (outn > take)
      outn = take;
    if (outn < 0)
      outn = 0;
    int n = withscores ? outn * 2 : outn;
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (int i = 0; i < outn; ++i) {
      size_t idx = match[skip + i];
      if (reply_bulk(c, z->arr[idx].member, z->arr[idx].mlen) < 0)
        return -1;
      if (withscores) {
        char sbuf[64];
        int sn = snprintf(sbuf, sizeof(sbuf), "%.17g", z->arr[idx].score);
        if (sn < 0 || reply_bulk(c, sbuf, (size_t)sn) < 0)
          return -1;
      }
    }
    return 0;
  }

  /* ---- parity commands: substr, moves, scans, streams ---- */
  if (cmd_eq(cmd, clen, "substr")) {
    /* SUBSTR is the deprecated spelling of GETRANGE. */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'substr' command");
    int64_t start = 0, stop = 0;
    if (!parse_i64(argv[2].p, argv[2].len, &start) ||
        !parse_i64(argv[3].p, argv[3].len, &stop))
      return reply_err(c, "ERR value is not an integer or out of range");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_bulk(c, "", 0);
    int64_t n = (int64_t)vl;
    if (start < 0)
      start += n;
    if (stop < 0)
      stop += n;
    if (start < 0)
      start = 0;
    if (stop >= n)
      stop = n - 1;
    if (start > stop || start >= n)
      return reply_bulk(c, "", 0);
    return reply_bulk(c, v + start, (size_t)(stop - start + 1));
  }
  if (cmd_eq(cmd, clen, "lmove") || cmd_eq(cmd, clen, "rpoplpush")) {
    /* LMOVE source destination LEFT|RIGHT LEFT|RIGHT
     * RPOPLPUSH source destination (the redis 5 spelling) */
    int isrpoplpush = cmd_eq(cmd, clen, "rpoplpush");
    int fromleft, toleft;
    if (isrpoplpush) {
      if (argc != 3)
        return reply_err(
            c, "ERR wrong number of arguments for 'rpoplpush' command");
      fromleft = 0;
      toleft = 1;
    } else {
      if (argc != 5)
        return reply_err(c, "ERR wrong number of arguments for 'lmove' command");
      if (cmd_eq(argv[3].p, argv[3].len, "left"))
        fromleft = 1;
      else if (cmd_eq(argv[3].p, argv[3].len, "right"))
        fromleft = 0;
      else
        return reply_err(c, "ERR syntax error");
      if (cmd_eq(argv[4].p, argv[4].len, "left"))
        toleft = 1;
      else if (cmd_eq(argv[4].p, argv[4].len, "right"))
        toleft = 0;
      else
        return reply_err(c, "ERR syntax error");
    }
    int wt = 0;
    ArList* src = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!src || src->len == 0)
      return reply_null_bulk(c);
    ArListNode* node = fromleft ? src->head : src->tail;
    if (!node)
      return reply_null_bulk(c);
    size_t vlen = node->vlen;
    char* vcopy = (char*)malloc(vlen ? vlen : 1);
    if (!vcopy)
      return reply_err(c, "ERR out of memory");
    memcpy(vcopy, node->val, vlen);
    /* unlink from the source */
    if (fromleft) {
      src->head = node->next;
      if (src->head)
        src->head->prev = NULL;
      else
        src->tail = NULL;
    } else {
      src->tail = node->prev;
      if (src->tail)
        src->tail->next = NULL;
      else
        src->head = NULL;
    }
    src->len--;
    /* push onto the destination */
    int wt2 = 0;
    const char* vcp = vcopy;
    ar_list_push(core, argv[2].p, argv[2].len, toleft, 1, &vcp, &vlen, &wt2);
    if (wt2) {
      free(vcopy);
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    core->ops++;
    repl_propagate(core, argv, argc);
    int rc = reply_bulk(c, vcopy, vlen);
    free(vcopy);
    return rc;
  }
  if (cmd_eq(cmd, clen, "sinterstore")) {
    /* SINTERSTORE destination key... — the intersection into a new set. */
    if (argc < 3)
      return reply_err(
          c, "ERR wrong number of arguments for 'sinterstore' command");
    int wt = 0;
    char** members = NULL;
    size_t* mlens = NULL;
    int count = 0;
    ar_set_smembers(core, argv[2].p, argv[2].len, &members, &mlens, &count,
                    &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    int nout = 0;
    if (members) {
      for (int i = 0; i < count; i++) {
        int inall = 1;
        for (int k = 3; k < argc && inall; k++) {
          int wt2 = 0;
          if (!ar_set_sismember(core, argv[k].p, argv[k].len, members[i],
                                mlens[i], &wt2))
            inall = 0;
        }
        if (inall)
          nout++;
      }
    }
    for (int i = 0; i < count; i++)
      free(members[i]);
    free(members);
    free(mlens);
    /* the destination holds the intersection */
    int wt3 = 0;
    ar_set_srem(core, argv[1].p, argv[1].len, 0, NULL, NULL, &wt3);
    ar_del_bin(core, argv[1].p, argv[1].len);
    int added = 0;
    char** keep = NULL;
    size_t* klens = NULL;
    int kcount = 0;
    ar_set_smembers(core, argv[2].p, argv[2].len, &keep, &klens, &kcount, &wt3);
    if (keep) {
      for (int i = 0; i < kcount; i++) {
        int inall = 1;
        for (int k = 3; k < argc && inall; k++) {
          int wt2 = 0;
          if (!ar_set_sismember(core, argv[k].p, argv[k].len, keep[i], klens[i],
                                &wt2))
            inall = 0;
        }
        if (inall) {
          const char* kp = keep[i];
          ar_set_sadd(core, argv[1].p, argv[1].len, 1, &kp, &klens[i], &wt3);
          added++;
        }
        free(keep[i]);
      }
    }
    free(keep);
    free(klens);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, added);
  }
  if (cmd_eq(cmd, clen, "sscan") || cmd_eq(cmd, clen, "zscan")) {
    /* SSCAN / ZSCAN key cursor — the members, like redis returns them. */
    int isset = cmd_eq(cmd, clen, "sscan");
    if (argc < 3)
      return reply_err(c, isset
                              ? "ERR wrong number of arguments for 'sscan' command"
                              : "ERR wrong number of arguments for 'zscan' command");
    /* the cursor has to be a number, like redis asks for */
    if (argv[2].len == 0 || argv[2].len >= 32)
      return reply_err(c, "ERR invalid cursor");
    char cbuf[32];
    memcpy(cbuf, argv[2].p, argv[2].len);
    cbuf[argv[2].len] = '\0';
    char* cend = NULL;
    strtoull(cbuf, &cend, 10);
    if (!cend || *cend != '\0')
      return reply_err(c, "ERR invalid cursor");
    int wt = 0;
    char** members = NULL;
    size_t* mlens = NULL;
    int count = 0;
    if (isset)
      ar_set_smembers(core, argv[1].p, argv[1].len, &members, &mlens, &count,
                      &wt);
    else {
      /* ZSCAN returns the member and its score, flat */
      ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
      if (z) {
        count = (int)z->len * 2;
        members = (char**)calloc((size_t)count, sizeof(char*));
        mlens = (size_t*)calloc((size_t)count, sizeof(size_t));
        if (!members || !mlens) {
          free(members);
          free(mlens);
          members = NULL;
          mlens = NULL;
          count = 0;
        } else {
          for (int i = 0; i < (int)z->len; i++) {
            char* mc = (char*)malloc(z->arr[i].mlen ? z->arr[i].mlen : 1);
            if (!mc)
              break;
            memcpy(mc, z->arr[i].member, z->arr[i].mlen);
            members[i * 2] = mc;
            mlens[i * 2] = z->arr[i].mlen;
            char sbuf[64];
            int sn = snprintf(sbuf, sizeof(sbuf), "%.17g", z->arr[i].score);
            if (sn < 0)
              sn = 0;
            char* sc = (char*)malloc((size_t)sn ? (size_t)sn : 1);
            if (!sc)
              break;
            memcpy(sc, sbuf, (size_t)sn);
            members[i * 2 + 1] = sc;
            mlens[i * 2 + 1] = (size_t)sn;
          }
        }
      }
    }
    if (wt) {
      if (members) {
        for (int i = 0; i < count; i++)
          free(members[i]);
        free(members);
        free(mlens);
      }
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*2\r\n");
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      if (members) {
        for (int i = 0; i < count; i++)
          free(members[i]);
        free(members);
        free(mlens);
      }
      return -1;
    }
    if (reply_bulk(c, "0", 1) < 0)
      return -1;
    hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", count);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (int i = 0; i < count; i++) {
      int rc = reply_bulk(c, members[i], mlens[i]);
      free(members[i]);
      if (rc < 0)
        return -1;
    }
    free(members);
    free(mlens);
    return 0;
  }
  if (cmd_eq(cmd, clen, "randomkey")) {
    /* RANDOMKEY — a key from the store. */
    if (argc != 1)
      return reply_err(c, "ERR wrong number of arguments for 'randomkey' command");
    char** keys = NULL;
    size_t* klens = NULL;
    size_t n = ar_keys(core, "*", 1, &keys, &klens);
    if (!n || !keys) {
      ar_scan_free(keys, klens, n);
      return reply_null_bulk(c);
    }
    size_t pick = (size_t)rand() % n;
    int rc = reply_bulk(c, keys[pick], klens[pick]);
    ar_scan_free(keys, klens, n);
    return rc;
  }
  if (cmd_eq(cmd, clen, "xdel")) {
    /* XDEL key id — the number of entries removed. */
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'xdel' command");
    int wt = 0;
    ArEntry* e = ar_entry_get_typed(core, argv[1].p, argv[1].len, AR_TYPE_STREAM,
                                    NULL, NULL, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    /* redis looks the key up first: a missing key answers 0 */
    if (!e)
      return reply_int(c, 0);
    uint64_t ms = 0, seq = 0;
    if (ar_stream_parse_id(argv[2].p, argv[2].len, &ms, &seq) != 0)
      return reply_err(c, "ERR Invalid stream ID specified as stream command argument");
    ArStream* st = (ArStream*)e->obj;
    if (!st)
      return reply_int(c, 0);
    ArStreamEntry* prev = NULL;
    ArStreamEntry* cur = st->head;
    int removed = 0;
    while (cur) {
      if (cur->ms == ms && cur->seq == seq) {
        if (prev)
          prev->next = cur->next;
        else
          st->head = cur->next;
        if (st->tail == cur)
          st->tail = prev;
        st->len--;
        removed++;
        break;
      }
      prev = cur;
      cur = cur->next;
    }
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, removed);
  }
  if (cmd_eq(cmd, clen, "xack")) {
    /* XACK key group id — the engine has no consumer groups, so nothing is
     * ever acknowledged. */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'xack' command");
    return reply_int(c, 0);
  }

  /* ---- parity commands: zset lex / range, xtrim, object ---- */
  if (cmd_eq(cmd, clen, "zrevrangebylex")) {
    /* ZREVRANGEBYLEX key max min — the members in the other order */
    if (argc != 4)
      return reply_err(
          c, "ERR wrong number of arguments for 'zrevrangebylex' command");
    int wt = 0;
    ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    const char* hib = argv[2].p;
    size_t hil = argv[2].len;
    const char* lob = argv[3].p;
    size_t lol = argv[3].len;
    /* the bounds are checked before the brackets are taken off */
    {
      const char* bounds[2];
      size_t blens[2];
      bounds[0] = argv[3].p;
      blens[0] = argv[3].len;
      bounds[1] = argv[2].p;
      blens[1] = argv[2].len;
      for (int bi = 0; bi < 2; ++bi) {
        const char* bp = bounds[bi];
        size_t bl = blens[bi];
        if (bl == 0)
          return reply_err(c, "ERR min or max not valid string range item");
        /* the open ends: "-" for the min, "+" for the max */
        if (bl == 1 && ((bi == 0 && bp[0] == '-') || (bi == 1 && bp[0] == '+')))
          continue;
        /* the rest has to be in brackets, like redis wants it */
        if (bp[0] != '(' && bp[0] != '[')
          return reply_err(c, "ERR min or max not valid string range item");
        bp++;
        bl--;
        if (bl == 0)
          return reply_err(c, "ERR min or max not valid string range item");
      }
    }
    int loex = 0, hiex = 0;
    if (lol && (lob[0] == '(' || lob[0] == '[')) {
      if (lob[0] == '(')
        loex = 1;
      lob++;
      lol--;
    }
    if (hil && (hib[0] == '(' || hib[0] == '[')) {
      if (hib[0] == '(')
        hiex = 1;
      hib++;
      hil--;
    }
    char lobuf[256], hibuf[256];
    if (lol >= sizeof(lobuf) || hil >= sizeof(hibuf))
      return reply_err(c, "ERR min or max is not a valid lex range");
    if (!z)
      return reply_array_empty(c);
    memcpy(lobuf, lob, lol);
    lobuf[lol] = '\0';
    memcpy(hibuf, hib, hil);
    hibuf[hil] = '\0';
    int lone = strcmp(lobuf, "-") == 0;
    int hione = strcmp(hibuf, "+") == 0;
    char** out = NULL;
    size_t* outlens = NULL;
    size_t outn = 0, outcap = 0;
    for (size_t i = 0; i < z->len; i++) {
      if (!lone) {
        int cmp =
            ar_lex_cmp(z->arr[i].member, z->arr[i].mlen, lobuf, strlen(lobuf));
        if (cmp < 0 || (cmp == 0 && loex))
          continue;
      }
      if (!hione) {
        int cmp =
            ar_lex_cmp(z->arr[i].member, z->arr[i].mlen, hibuf, strlen(hibuf));
        if (cmp > 0 || (cmp == 0 && hiex))
          continue;
      }
      if (outn == outcap) {
        size_t ncap = outcap ? outcap * 2 : 16;
        char** no = (char**)realloc(out, ncap * sizeof(char*));
        size_t* nl = (size_t*)realloc(outlens, ncap * sizeof(size_t));
        if (!no || !nl)
          break;
        out = no;
        outlens = nl;
        outcap = ncap;
      }
      out[outn] = (char*)z->arr[i].member;
      outlens[outn] = z->arr[i].mlen;
      outn++;
    }
    /* the other way round */
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", outn);
    int rc = 0;
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      rc = -1;
    } else {
      for (size_t i = outn; i > 0; --i) {
        size_t idx = i - 1;
        if (reply_bulk(c, out[idx], outlens[idx]) < 0) {
          rc = -1;
          break;
        }
      }
    }
    free(out);
    free(outlens);
    core->ops++;
    return rc;
  }
  if (cmd_eq(cmd, clen, "zrangebylex") || cmd_eq(cmd, clen, "zremrangebyscore") ||
      cmd_eq(cmd, clen, "zremrangebyrank") || cmd_eq(cmd, clen, "zrangestore")) {
    int islex = cmd_eq(cmd, clen, "zrangebylex");
    int isrm = cmd_eq(cmd, clen, "zremrangebyscore");
    int isrmrank = cmd_eq(cmd, clen, "zremrangebyrank");
    if (islex) {
      /* ZRANGEBYLEX key min max */
      if (argc != 4)
        return reply_err(
            c, "ERR wrong number of arguments for 'zrangebylex' command");
      int wt = 0;
      ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
      if (wt)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      /* redis 8 returns the members in lex order regardless of the score */
      int loex = 0, hiex = 0;
      const char* lob = argv[2].p;
      size_t lol = argv[2].len;
      const char* hib = argv[3].p;
      size_t hil = argv[3].len;
      char lobuf[256], hibuf[256];
      /* the bounds are checked before the brackets are taken off */
      {
        const char* bounds[2];
        size_t blens[2];
        bounds[0] = lob;
        blens[0] = lol;
        bounds[1] = hib;
        blens[1] = hil;
        for (int bi = 0; bi < 2; ++bi) {
          const char* bp = bounds[bi];
          size_t bl = blens[bi];
          if (bl == 0)
            return reply_err(c, "ERR min or max not valid string range item");
          /* the open ends: "-" for the min, "+" for the max */
          if (bl == 1 && ((bi == 0 && bp[0] == '-') || (bi == 1 && bp[0] == '+')))
            continue;
          /* the rest has to be in brackets, like redis wants it */
          if (bp[0] != '(' && bp[0] != '[')
            return reply_err(c, "ERR min or max not valid string range item");
          bp++;
          bl--;
          if (bl == 0)
            return reply_err(c, "ERR min or max not valid string range item");
        }
      }
      if (lol && (lob[0] == '(' || lob[0] == '[')) {
        if (lob[0] == '(')
          loex = 1;
        lob++;
        lol--;
      }
      if (hil && (hib[0] == '(' || hib[0] == '[')) {
        if (hib[0] == '(')
          hiex = 1;
        hib++;
        hil--;
      }
      if (lol >= sizeof(lobuf) || hil >= sizeof(hibuf))
        return reply_err(c, "ERR min or max is not a valid lex range");
      if (!z)
        return reply_array_empty(c);
      memcpy(lobuf, lob, lol);
      lobuf[lol] = '\0';
      memcpy(hibuf, hib, hil);
      hibuf[hil] = '\0';
      /* "-" is the lowest bound and "+" the highest */
      int lone = strcmp(lobuf, "-") == 0;
      int hione = strcmp(hibuf, "+") == 0;
      char** out = NULL;
      size_t outn = 0, outcap = 0;
      for (size_t i = 0; i < z->len; i++) {
        if (!lone) {
          int cmp = ar_lex_cmp(z->arr[i].member, z->arr[i].mlen, lobuf,
                               strlen(lobuf));
          if (cmp < 0 || (cmp == 0 && loex))
            continue;
        }
        if (!hione) {
          int cmp = ar_lex_cmp(z->arr[i].member, z->arr[i].mlen, hibuf,
                               strlen(hibuf));
          if (cmp > 0 || (cmp == 0 && hiex))
            continue;
        }
        if (outn == outcap) {
          size_t ncap = outcap ? outcap * 2 : 16;
          char** no = (char**)realloc(out, ncap * sizeof(char*));
          if (!no)
            break;
          out = no;
          outcap = ncap;
        }
        out[outn++] = z->arr[i].member;
      }
      /* the members come out in lex order */
      for (size_t i = 1; i < outn; i++) {
        char* key = out[i];
        size_t j = i;
        while (j > 0 && ar_lex_cmp(out[j - 1], strlen(out[j - 1]), key,
                                   strlen(key)) > 0) {
          out[j] = out[j - 1];
          j--;
        }
        out[j] = key;
      }
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", outn);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
        free(out);
        return -1;
      }
      for (size_t i = 0; i < outn; i++)
        if (reply_bulk(c, out[i], strlen(out[i])) < 0) {
          free(out);
          return -1;
        }
      free(out);
      return 0;
    }
    if (isrm) {
      /* ZREMRANGEBYSCORE key min max */
      if (argc != 4)
        return reply_err(
            c, "ERR wrong number of arguments for 'zremrangebyscore' command");
      int wt = 0;
      ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
      if (wt)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      if (!z)
        return reply_int(c, 0);
      double lo = 0, hi = 0;
      int loex = 0, hiex = 0;
      if (!parse_score_bound(argv[2].p, argv[2].len, &lo, &loex) ||
          !parse_score_bound(argv[3].p, argv[3].len, &hi, &hiex))
        return reply_err(c, "ERR min or max is not a float");
      size_t removed = 0;
      size_t keep = 0;
      for (size_t i = 0; i < z->len; i++) {
        double sc = z->arr[i].score;
        int in = loex ? (sc > lo) : (sc >= lo);
        in = in && (hiex ? (sc < hi) : (sc <= hi));
        if (in)
          removed++;
        else
          keep++;
      }
      if (removed) {
        size_t w = 0;
        for (size_t i = 0; i < z->len; i++) {
          double sc = z->arr[i].score;
          int in = loex ? (sc > lo) : (sc >= lo);
          in = in && (hiex ? (sc < hi) : (sc <= hi));
          if (in)
            continue;
          z->arr[w++] = z->arr[i];
        }
        z->len = keep;
      }
      core->ops++;
      repl_propagate(core, argv, argc);
      return reply_int(c, (int64_t)removed);
    }
    if (isrmrank) {
      /* ZREMRANGEBYRANK key start stop */
      if (argc != 4)
        return reply_err(
            c, "ERR wrong number of arguments for 'zremrangebyrank' command");
      int wt = 0;
      ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
      if (wt)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      int64_t start = 0, stop = 0;
      if (!parse_i64(argv[2].p, argv[2].len, &start) ||
          !parse_i64(argv[3].p, argv[3].len, &stop))
        return reply_err(c, "ERR value is not an integer or out of range");
      if (!z)
        return reply_int(c, 0);
      int64_t n = (int64_t)z->len;
      if (start < 0)
        start += n;
      if (stop < 0)
        stop += n;
      if (start < 0)
        start = 0;
      if (stop >= n)
        stop = n - 1;
      if (start > stop || start >= n)
        return reply_int(c, 0);
      size_t removed = (size_t)(stop - start + 1);
      size_t w = 0;
      for (size_t i = 0; i < z->len; i++) {
        if (i >= (size_t)start && i <= (size_t)stop)
          continue;
        z->arr[w++] = z->arr[i];
      }
      z->len -= removed;
      core->ops++;
      repl_propagate(core, argv, argc);
      return reply_int(c, (int64_t)removed);
    }
    /* ZRANGESTORE destination source min max */
    if (argc != 5)
      return reply_err(
          c, "ERR wrong number of arguments for 'zrangestore' command");
    int wt = 0;
    ArZSet* z = ar_zset_get(core, argv[2].p, argv[2].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    double lo = 0, hi = 0;
    int loex = 0, hiex = 0;
    if (!parse_score_bound(argv[3].p, argv[3].len, &lo, &loex) ||
        !parse_score_bound(argv[4].p, argv[4].len, &hi, &hiex))
      return reply_err(c, "ERR value is not an integer or out of range");
    const char* members[64];
    size_t mlens[64];
    double scores[64];
    int n = 0;
    if (z) {
      for (size_t i = 0; i < z->len && n < 64; i++) {
        double sc = z->arr[i].score;
        int in = loex ? (sc > lo) : (sc >= lo);
        in = in && (hiex ? (sc < hi) : (sc <= hi));
        if (!in)
          continue;
        members[n] = z->arr[i].member;
        mlens[n] = z->arr[i].mlen;
        scores[n] = sc;
        n++;
      }
    }
    ar_del_bin(core, argv[1].p, argv[1].len);
    if (n)
      ar_zset_zadd(core, argv[1].p, argv[1].len, n, scores, members, mlens,
                   &wt);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "xtrim")) {
    /* XTRIM key MAXLEN n — keep the last n entries. */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'xtrim' command");
    if (!cmd_eq(argv[2].p, argv[2].len, "maxlen"))
      return reply_err(c, "ERR syntax error");
    char nbuf[32];
    if (argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[3].p, argv[3].len);
    nbuf[argv[3].len] = '\0';
    char* e2 = NULL;
    long long maxlen = strtoll(nbuf, &e2, 10);
    if (!e2 || *e2 != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    ArEntry* e = ar_entry_get_typed(core, argv[1].p, argv[1].len, AR_TYPE_STREAM,
                                    NULL, NULL, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!e)
      return reply_int(c, 0);
    ArStream* st = (ArStream*)e->obj;
    if (!st)
      return reply_int(c, 0);
    long long removed = 0;
    while (st->len > (size_t)maxlen && st->head) {
      ArStreamEntry* cur = st->head;
      st->head = cur->next;
      if (!st->head)
        st->tail = NULL;
      st->len--;
      removed++;
    }
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, removed);
  }
  if (cmd_eq(cmd, clen, "sort")) {
    /* SORT key — the list's elements in order: numbers first (numeric
     * order), then the rest (lexicographic), like redis. */
    if (argc != 2) {
      if (argc < 2)
        return reply_err(c, "ERR wrong number of arguments for 'sort' command");
      /* the BY / GET / LIMIT options are not supported yet */
      return reply_err(c, "ERR syntax error");
    }
    int wt = 0;
    ArList* l = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    size_t n = l ? l->len : 0;
    char** nums = (char**)calloc(n ? n : 1, sizeof(char*));
    size_t* nlens = (size_t*)calloc(n ? n : 1, sizeof(size_t));
    double* nvals = (double*)calloc(n ? n : 1, sizeof(double));
    char** strs = (char**)calloc(n ? n : 1, sizeof(char*));
    size_t* slens = (size_t*)calloc(n ? n : 1, sizeof(size_t));
    size_t nn = 0, ns = 0;
    int bad = 0;
    /* a missing key sorts to an empty list, not to an error */
    if (nums && nlens && nvals && strs && slens) {
      for (ArListNode* node = l ? l->head : NULL; node; node = node->next) {
        char buf[64];
        size_t len = node->vlen < sizeof(buf) - 1 ? node->vlen : sizeof(buf) - 1;
        memcpy(buf, node->val, len);
        buf[len] = '\0';
        char* end = NULL;
        double dv = strtod(buf, &end);
        if (len > 0 && end && *end == '\0') {
          nvals[nn] = dv;
          nums[nn] = (char*)malloc(len ? len : 1);
          if (!nums[nn])
            break;
          memcpy(nums[nn], node->val, len);
          nlens[nn] = len;
          nn++;
        } else {
          strs[ns] = (char*)malloc(len ? len : 1);
          if (!strs[ns])
            break;
          memcpy(strs[ns], node->val, len);
          slens[ns] = len;
          ns++;
        }
      }
    } else {
      bad = 1;
    }
    if (bad) {
      free(nums); free(nlens); free(nvals); free(strs); free(slens);
      return reply_err(c, "ERR out of memory");
    }
    /* the numbers in numeric order */
    for (size_t i = 1; i < nn; i++) {
      double key = nvals[i];
      char* kp = nums[i];
      size_t klen = nlens[i];
      size_t j = i;
      while (j > 0 && nvals[j - 1] > key) {
        nvals[j] = nvals[j - 1];
        nums[j] = nums[j - 1];
        nlens[j] = nlens[j - 1];
        j--;
      }
      nvals[j] = key;
      nums[j] = kp;
      nlens[j] = klen;
    }
    /* the strings in lexicographic order */
    for (size_t i = 1; i < ns; i++) {
      char* key = strs[i];
      size_t klen = slens[i];
      size_t j = i;
      while (j > 0 &&
             ar_lex_cmp(strs[j - 1], slens[j - 1], key, klen) > 0) {
        strs[j] = strs[j - 1];
        slens[j] = slens[j - 1];
        j--;
      }
      strs[j] = key;
      slens[j] = klen;
    }
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", nn + ns);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      for (size_t i = 0; i < nn; i++) free(nums[i]);
      for (size_t i = 0; i < ns; i++) free(strs[i]);
      free(nums); free(nlens); free(nvals); free(strs); free(slens);
      return -1;
    }
    for (size_t i = 0; i < nn; i++) {
      int rc = reply_bulk(c, nums[i], nlens[i]);
      free(nums[i]);
      if (rc < 0) {
        for (size_t k = i + 1; k < nn; k++) free(nums[k]);
        for (size_t k = 0; k < ns; k++) free(strs[k]);
        free(nums); free(nlens); free(nvals); free(strs); free(slens);
        return -1;
      }
    }
    for (size_t i = 0; i < ns; i++) {
      int rc = reply_bulk(c, strs[i], slens[i]);
      free(strs[i]);
      if (rc < 0) {
        for (size_t k = i + 1; k < ns; k++) free(strs[k]);
        free(nums); free(nlens); free(nvals); free(strs); free(slens);
        return -1;
      }
    }
    free(nums); free(nlens); free(nvals); free(strs); free(slens);
    return 0;
  }
  if (cmd_eq(cmd, clen, "object")) {
    /* OBJECT subcommand key — redis names the unknown subcommand. */
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'object' command");
    if (cmd_eq(argv[1].p, argv[1].len, "encoding") && argc == 3) {
      const char* v = NULL;
      size_t vl = 0;
      int gr = get_ptr(core, argv[2].p, argv[2].len, &v, &vl);
      if (gr < 0)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      if (!gr)
        return reply_null_bulk(c);
      return reply_bulk(c, "embstr", 6);
    }
    char msg[256];
    char sub[128];
    size_t subl = argv[1].len < sizeof(sub) - 1 ? argv[1].len : sizeof(sub) - 1;
    memcpy(sub, argv[1].p, subl);
    sub[subl] = '\0';
    snprintf(msg, sizeof(msg),
             "ERR unknown subcommand '%s'. Try OBJECT HELP.", sub);
    return reply_err(c, msg);
  }

  /* ---- parity commands: zset, set, stream, keys ---- */
  if (cmd_eq(cmd, clen, "zincrby")) {
    /* ZINCRBY key delta member */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'zincrby' command");
    char dbuf[64];
    if (argv[2].len == 0 || argv[2].len >= sizeof(dbuf))
      return reply_err(c, "ERR value is not a valid float");
    memcpy(dbuf, argv[2].p, argv[2].len);
    dbuf[argv[2].len] = '\0';
    char* endp = NULL;
    double delta = strtod(dbuf, &endp);
    if (!endp || *endp != '\0')
      return reply_err(c, "ERR value is not a valid float");
    int wt = 0;
    size_t ml = 0;
    char* cur = ar_zset_zscore(core, argv[1].p, argv[1].len, argv[3].p,
                               argv[3].len, &ml, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    double base = 0;
    if (cur) {
      base = atof(cur);
      free(cur);
    }
    double nv = base + delta;
    if (nv != nv || nv > 1.7976931348623157e308 || nv < -1.7976931348623157e308)
      return reply_err(c, "ERR increment would produce NaN or Infinity");
    ar_zset_zadd(core, argv[1].p, argv[1].len, 1, &nv, &argv[3].p, &argv[3].len,
                 &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    core->ops++;
    repl_propagate(core, argv, argc);
    char out[64];
    int n = snprintf(out, sizeof(out), "%.17g", nv);
    if (strchr(out, '.')) {
      char* p = out + n - 1;
      while (*p == '0') {
        p--;
        n--;
      }
      if (*p == '.')
        n--;
    }
    return reply_bulk(c, out, (size_t)n);
  }
  if (cmd_eq(cmd, clen, "zrevrange") || cmd_eq(cmd, clen, "zcount")) {
    int iscount = cmd_eq(cmd, clen, "zcount");
    if (argc != 4)
      return reply_err(c, iscount
                              ? "ERR wrong number of arguments for 'zcount' command"
                              : "ERR wrong number of arguments for 'zrevrange' command");
    int wt = 0;
    ArZSet* z = ar_zset_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    double lo = -1.7976931348623157e308, hi = 1.7976931348623157e308;
    int loex = 0, hiex = 0;
    for (int side = 0; side < 2; side++) {
      const char* b = side ? argv[3].p : argv[2].p;
      size_t bl = side ? argv[3].len : argv[2].len;
      char* bb = (char*)malloc(bl + 2);
      if (!bb)
        return reply_err(c, "ERR out of memory");
      size_t off = 0;
      int excl = 0;
      if (bl && b[0] == '(') {
        excl = 1;
        off = 1;
      }
      memcpy(bb + off, b + off, bl - off);
      bb[bl - off] = '\0';
      double bv;
      if (strcmp(bb, "-inf") == 0)
        bv = -1.7976931348623157e308;
      else if (strcmp(bb, "+inf") == 0)
        bv = 1.7976931348623157e308;
      else {
        char* e3 = NULL;
        bv = strtod(bb, &e3);
        if (!e3 || *e3 != '\0') {
          free(bb);
          return reply_err(c, "ERR min or max is not a float");
        }
      }
      free(bb);
      if (side)
        hi = bv, hiex = excl;
      else
        lo = bv, loex = excl;
    }
    size_t nmatch = 0;
    for (size_t i = 0; i < (z ? z->len : 0); i++) {
      double sc = z->arr[i].score;
      int in = loex ? (sc > lo) : (sc >= lo);
      in = in && (hiex ? (sc < hi) : (sc <= hi));
      if (in)
        nmatch++;
    }
    if (iscount)
      return reply_int(c, (int64_t)nmatch);
    if (!z) {
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*0\r\n");
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
        return -1;
      return 0;
    }
    long long s0 = 0, p0 = -1;
    char sbuf[32], pbuf[32];
    memcpy(sbuf, argv[2].p, argv[2].len);
    sbuf[argv[2].len] = '\0';
    memcpy(pbuf, argv[3].p, argv[3].len);
    pbuf[argv[3].len] = '\0';
    char* e4 = NULL;
    s0 = strtoll(sbuf, &e4, 10);
    if (!e4 || *e4 != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    p0 = strtoll(pbuf, &e4, 10);
    if (!e4 || *e4 != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    long long n = (long long)z->len;
    if (s0 < 0)
      s0 += n;
    if (p0 < 0)
      p0 += n;
    if (s0 < 0)
      s0 = 0;
    if (p0 >= n)
      p0 = n - 1;
    if (s0 > p0 || s0 >= n) {
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*0\r\n");
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
        return -1;
      return 0;
    }
    long long outn = p0 - s0 + 1;
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%lld\r\n", outn);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (long long i = s0; i <= p0; i++) {
      size_t idx = (size_t)(n - 1 - i); /* the reverse order */
      if (reply_bulk(c, z->arr[idx].member, z->arr[idx].mlen) < 0)
        return -1;
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "smove")) {
    /* SMOVE source destination member */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'smove' command");
    int wt = 0;
    int in = ar_set_sismember(core, argv[1].p, argv[1].len, argv[3].p,
                              argv[3].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!in)
      return reply_int(c, 0);
    ar_set_srem(core, argv[1].p, argv[1].len, 1, &argv[3].p, &argv[3].len, &wt);
    ar_set_sadd(core, argv[2].p, argv[2].len, 1, &argv[3].p, &argv[3].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, 1);
  }
  if (cmd_eq(cmd, clen, "touch")) {
    /* TOUCH key — 1 when the key exists. */
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'touch' command");
    int n = 0;
    for (int i = 1; i < argc; i++) {
      if (ar_exists_bin(core, argv[i].p, argv[i].len))
        n++;
    }
    core->ops++;
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "copy")) {
    /* COPY source destination [REPLACE] — only strings for now. */
    if (argc != 3 && argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'copy' command");
    if (argc == 4 && !cmd_eq(argv[3].p, argv[3].len, "replace"))
      return reply_err(c, "ERR syntax error");
    const char* v = NULL;
    size_t vl = 0;
    int gr = get_ptr(core, argv[1].p, argv[1].len, &v, &vl);
    if (gr < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!gr)
      return reply_int(c, 0);
    ar_set_bin(core, argv[2].p, argv[2].len, v, vl);
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, 1);
  }
  if (cmd_eq(cmd, clen, "expiretime") || cmd_eq(cmd, clen, "pexpiretime")) {
    /* EXPIRETIME / PEXPIRETIME key — the absolute deadline. */
    int ms = cmd_eq(cmd, clen, "pexpiretime");
    if (argc != 2)
      return reply_err(c, ms
                              ? "ERR wrong number of arguments for 'pexpiretime' command"
                              : "ERR wrong number of arguments for 'expiretime' command");
    int64_t ttl = ms ? ar_pttl(core, argv[1].p, argv[1].len)
                     : ar_ttl(core, argv[1].p, argv[1].len);
    if (ttl == -2)
      return reply_int(c, -2);
    if (ttl == -1)
      return reply_int(c, -1);
    uint64_t now = ar_now_ms();
    uint64_t at = now + (ms ? (uint64_t)ttl : (uint64_t)ttl * 1000);
    if (!ms)
      at = (at / 1000) * 1000; /* seconds */
    return reply_int(c, (int64_t)at);
  }

  /* ---- list / hash / set / zset parity commands ---- */
  if (cmd_eq(cmd, clen, "lpushx") || cmd_eq(cmd, clen, "rpushx")) {
    /* LPUSHX / RPUSHX: push only when the list exists. */
    int left = cmd_eq(cmd, clen, "lpushx");
    if (argc != 3)
      return reply_err(c, left
                              ? "ERR wrong number of arguments for 'lpushx' command"
                              : "ERR wrong number of arguments for 'rpushx' command");
    int wt = 0;
    int64_t have = ar_list_llen(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (have <= 0)
      return reply_int(c, 0);
    int64_t n = ar_list_push(core, argv[1].p, argv[1].len, left, 1, &argv[2].p,
                             &argv[2].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "linsert")) {
    /* LINSERT key BEFORE|AFTER pivot element */
    if (argc != 5)
      return reply_err(c, "ERR wrong number of arguments for 'linsert' command");
    int before;
    if (cmd_eq(argv[2].p, argv[2].len, "before"))
      before = 1;
    else if (cmd_eq(argv[2].p, argv[2].len, "after"))
      before = 0;
    else
      return reply_err(c, "ERR syntax error");
    int wt = 0;
    ArList* l = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!l)
      return reply_int(c, 0);
    ArListNode* pivot = NULL;
    for (ArListNode* n = l->head; n; n = n->next) {
      if (n->vlen == argv[3].len && memcmp(n->val, argv[3].p, n->vlen) == 0) {
        pivot = n;
        break;
      }
    }
    if (!pivot)
      return reply_int(c, -1);
    ArListNode* node = (ArListNode*)calloc(1, sizeof(ArListNode));
    if (!node)
      return reply_err(c, "ERR out of memory");
    node->val = (char*)malloc(argv[4].len ? argv[4].len : 1);
    if (!node->val) {
      free(node);
      return reply_err(c, "ERR out of memory");
    }
    memcpy(node->val, argv[4].p, argv[4].len);
    node->vlen = argv[4].len;
    if (before) {
      node->next = pivot;
      node->prev = pivot->prev;
      if (pivot->prev)
        pivot->prev->next = node;
      else
        l->head = node;
      pivot->prev = node;
    } else {
      node->prev = pivot;
      node->next = pivot->next;
      if (pivot->next)
        pivot->next->prev = node;
      else
        l->tail = node;
      pivot->next = node;
    }
    l->len++;
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, (int64_t)l->len);
  }
  if (cmd_eq(cmd, clen, "lset")) {
    /* LSET key index element */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'lset' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    char* e2 = NULL;
    long long idx = strtoll(nbuf, &e2, 10);
    if (!e2 || *e2 != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    ArList* l = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!l)
      return reply_err(c, "ERR no such key");
    if (idx < 0)
      idx += (long long)l->len;
    if (idx < 0 || idx >= (long long)l->len)
      return reply_err(c, "ERR index out of range");
    ArListNode* n = l->head;
    for (long long i = 0; i < idx && n; i++)
      n = n->next;
    if (!n)
      return reply_err(c, "ERR index out of range");
    char* nv = (char*)malloc(argv[3].len ? argv[3].len : 1);
    if (!nv)
      return reply_err(c, "ERR out of memory");
    memcpy(nv, argv[3].p, argv[3].len);
    size_t nlen = argv[3].len;
    free(n->val);
    n->val = nv;
    n->vlen = nlen;
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }
  if (cmd_eq(cmd, clen, "lpos")) {
    /* LPOS key element [RANK r] [COUNT c [MAXLEN m]] */
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'lpos' command");
    long long rank = 1, count = 0, maxlen = 0;
    for (int i = 3; i < argc;) {
      char* e3 = NULL;
      if (cmd_eq(argv[i].p, argv[i].len, "rank") && i + 1 < argc) {
        rank = strtoll(argv[i + 1].p, &e3, 10);
        i += 2;
      } else if (cmd_eq(argv[i].p, argv[i].len, "count") && i + 1 < argc) {
        count = strtoll(argv[i + 1].p, &e3, 10);
        i += 2;
      } else if (cmd_eq(argv[i].p, argv[i].len, "maxlen") && i + 1 < argc) {
        maxlen = strtoll(argv[i + 1].p, &e3, 10);
        i += 2;
      } else {
        return reply_err(c, "ERR syntax error");
      }
    }
    int wt = 0;
    ArList* l = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!l)
      return reply_null_bulk(c);
    long long hits[256];
    long long nh = 0;
    long long i = 0;
    for (ArListNode* n = l->head; n && nh < 256; n = n->next, i++) {
      if (n->vlen == argv[2].len && memcmp(n->val, argv[2].p, n->vlen) == 0)
        hits[nh++] = i;
    }
    if (nh == 0)
      return reply_null_bulk(c);
    if (rank < 0)
      rank += nh + 1;
    if (rank < 1)
      return reply_null_bulk(c);
    if (rank > nh)
      return reply_null_bulk(c);
    long long start = rank - 1;
    if (count > 0) {
      long long n = nh - start;
      if (n > count)
        n = count;
      if (maxlen > 0 && n > maxlen)
        n = maxlen;
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%lld\r\n", n);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
        return -1;
      for (long long k = 0; k < n; k++) {
        char ibuf[32];
        int in = snprintf(ibuf, sizeof(ibuf), "%lld", hits[start + k]);
        if (in < 0 || reply_bulk(c, ibuf, (size_t)in) < 0)
          return -1;
      }
      return 0;
    }
    return reply_int(c, hits[start]);
  }
  if (cmd_eq(cmd, clen, "hsetnx")) {
    /* HSETNX key field value */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'hsetnx' command");
    int wt = 0;
    int ex = ar_hash_hexists(core, argv[1].p, argv[1].len, argv[2].p,
                             argv[2].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (ex)
      return reply_int(c, 0);
    ar_hash_hset(core, argv[1].p, argv[1].len, 1, &argv[2].p, &argv[2].len,
                 &argv[3].p, &argv[3].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_int(c, 1);
  }
  if (cmd_eq(cmd, clen, "hstrlen")) {
    /* HSTRLEN key field */
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'hstrlen' command");
    int wt = 0;
    size_t vl = 0;
    char* v = ar_hash_hget(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           &vl, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!v)
      return reply_int(c, 0);
    free(v);
    return reply_int(c, (int64_t)vl);
  }
  if (cmd_eq(cmd, clen, "hincrbyfloat")) {
    /* HINCRBYFLOAT key field delta */
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'hincrbyfloat' command");
    char dbuf[64];
    if (argv[3].len == 0 || argv[3].len >= sizeof(dbuf))
      return reply_err(c, "ERR value is not a valid float");
    memcpy(dbuf, argv[3].p, argv[3].len);
    dbuf[argv[3].len] = '\0';
    char* endp = NULL;
    double delta = strtod(dbuf, &endp);
    if (!endp || *endp != '\0')
      return reply_err(c, "ERR value is not a valid float");
    int wt = 0;
    size_t vl = 0;
    char* v = ar_hash_hget(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           &vl, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    double cur = 0;
    if (v) {
      char vbuf[64];
      if (vl == 0 || vl >= sizeof(vbuf)) {
        free(v);
        return reply_err(c, "ERR value is not a valid float");
      }
      memcpy(vbuf, v, vl);
      vbuf[vl] = '\0';
      char* e2 = NULL;
      cur = strtod(vbuf, &e2);
      free(v);
      if (!e2 || *e2 != '\0')
        return reply_err(c, "ERR value is not a valid float");
    }
    double nv = cur + delta;
    if (nv != nv || nv > 1.7976931348623157e308 || nv < -1.7976931348623157e308)
      return reply_err(c, "ERR increment would produce NaN or Infinity");
    char out[64];
    int n = snprintf(out, sizeof(out), "%.17g", nv);
    if (strchr(out, '.')) {
      char* p = out + n - 1;
      while (*p == '0') {
        p--;
        n--;
      }
      if (*p == '.')
        n--;
    }
    size_t outlen = (size_t)n;
    const char* outp = out;
    ar_hash_hset(core, argv[1].p, argv[1].len, 1, &argv[2].p, &argv[2].len, &outp,
                 &outlen, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    core->ops++;
    repl_propagate(core, argv, argc);
    return reply_bulk(c, out, (size_t)n);
  }

  /* ---- P3.16b LIST ---- */
  if (cmd_eq(cmd, clen, "lpush") || cmd_eq(cmd, clen, "rpush")) {
    if (argc < 3)
      return reply_err(c, cmd_eq(cmd, clen, "lpush")
                              ? "ERR wrong number of arguments for 'lpush' command"
                              : "ERR wrong number of arguments for 'rpush' command");
    int left = cmd_eq(cmd, clen, "lpush");
    int nv = argc - 2;
    const char* vals[64];
    size_t vlens[64];
    if (nv > 64)
      return reply_err(c, "ERR too many values");
    for (int i = 0; i < nv; ++i) {
      vals[i] = argv[2 + i].p;
      vlens[i] = argv[2 + i].len;
    }
    int wt = 0;
    int64_t len = ar_list_push(core, argv[1].p, argv[1].len, left, nv, vals,
                               vlens, &wt);
    if (wt || len < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    repl_propagate(core, argv, argc);
    return reply_int(c, len);
  }
  if (cmd_eq(cmd, clen, "lpop") || cmd_eq(cmd, clen, "rpop")) {
    int left = cmd_eq(cmd, clen, "lpop");
    if (argc < 2 || argc > 3)
      return reply_err(c, left
                              ? "ERR wrong number of arguments for 'lpop' command"
                              : "ERR wrong number of arguments for 'rpop' command");
    if (argc == 3) {
      /* LPOP key count / RPOP key count — an array of the popped elements;
       * a missing key answers with a null array. */
      char nbuf[32];
      if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
        return reply_err(c, "ERR value is not an integer or out of range");
      memcpy(nbuf, argv[2].p, argv[2].len);
      nbuf[argv[2].len] = '\0';
      char* e2 = NULL;
      long long cv = strtoll(nbuf, &e2, 10);
      if (!e2 || *e2 != '\0')
        return reply_err(c, "ERR value is not an integer or out of range");
      if (cv < 0)
        return reply_err(c, "ERR value is out of range, must be positive");
      int wt = 0;
      int64_t have = ar_list_llen(core, argv[1].p, argv[1].len, &wt);
      if (wt)
        return reply_err(
            c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      if (have <= 0)
        return reply_null_array(c);
      long long take = cv < have ? cv : have;
      char** vals = (char**)calloc((size_t)take, sizeof(char*));
      size_t* vlens = (size_t*)calloc((size_t)take, sizeof(size_t));
      if (!vals || !vlens) {
        free(vals);
        free(vlens);
        return reply_err(c, "ERR out of memory");
      }
      long long got = 0;
      for (long long i = 0; i < take; ++i) {
        size_t ol = 0;
        int wt2 = 0;
        char* v = ar_list_pop(core, argv[1].p, argv[1].len, left, &ol, &wt2);
        if (!v)
          break;
        vals[got] = v;
        vlens[got] = ol;
        got++;
      }
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%lld\r\n", got);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
        for (long long i = 0; i < got; ++i)
          free(vals[i]);
        free(vals);
        free(vlens);
        return -1;
      }
      for (long long i = 0; i < got; ++i) {
        int rc = reply_bulk(c, vals[i], vlens[i]);
        free(vals[i]);
        if (rc < 0) {
          free(vals);
          free(vlens);
          return -1;
        }
      }
      free(vals);
      free(vlens);
      core->ops++;
      repl_propagate(core, argv, argc);
      return 0;
    }
    int wt = 0;
    size_t ol = 0;
    char* v = ar_list_pop(core, argv[1].p, argv[1].len, left, &ol, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!v)
      return reply_null_bulk(c);
    repl_propagate(core, argv, argc);
    int rc = reply_bulk(c, v, ol);
    free(v);
    return rc;
  }
  if (cmd_eq(cmd, clen, "llen")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'llen' command");
    int wt = 0;
    int64_t n = ar_list_llen(core, argv[1].p, argv[1].len, &wt);
    if (wt || n < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "lindex")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'lindex' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    char* end = NULL;
    long long idx = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    size_t ol = 0;
    char* v = ar_list_lindex(core, argv[1].p, argv[1].len, (int64_t)idx, &ol,
                             &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!v)
      return reply_null_bulk(c);
    int rc = reply_bulk(c, v, ol);
    free(v);
    return rc;
  }
  if (cmd_eq(cmd, clen, "lrange")) {
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'lrange' command");
    char nbuf[32];
    long long start, stop;
    char* end = NULL;
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf) ||
        argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    start = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[3].p, argv[3].len);
    nbuf[argv[3].len] = '\0';
    end = NULL;
    stop = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    ArList* l = ar_list_get(core, argv[1].p, argv[1].len, &wt);
    if (wt)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!l || l->len == 0)
      return wbuf_append(c, "*0\r\n", 4);
    int64_t len = (int64_t)l->len;
    if (start < 0)
      start = len + start;
    if (stop < 0)
      stop = len + stop;
    if (start < 0)
      start = 0;
    if (stop >= len)
      stop = len - 1;
    if (start > stop || start >= len)
      return wbuf_append(c, "*0\r\n", 4);
    int n = (int)(stop - start + 1);
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    ArListNode* node = l->head;
    for (int64_t i = 0; i < start && node; ++i)
      node = node->next;
    for (int i = 0; i < n && node; ++i) {
      if (reply_bulk(c, node->val, node->vlen) < 0)
        return -1;
      node = node->next;
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "lrem")) {
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'lrem' command");
    char nbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    char* end = NULL;
    long long count = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    int64_t rem = ar_list_lrem(core, argv[1].p, argv[1].len, (int64_t)count,
                               argv[3].p, argv[3].len, &wt);
    if (wt || rem < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rem > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, rem);
  }
  if (cmd_eq(cmd, clen, "ltrim")) {
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'ltrim' command");
    char nbuf[32];
    long long start, stop;
    char* end = NULL;
    if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf) ||
        argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[2].p, argv[2].len);
    nbuf[argv[2].len] = '\0';
    start = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[3].p, argv[3].len);
    nbuf[argv[3].len] = '\0';
    end = NULL;
    stop = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0;
    int rc = ar_list_ltrim(core, argv[1].p, argv[1].len, start, stop, &wt);
    if (wt || rc < 0)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    repl_propagate(core, argv, argc);
    return reply_ok(c);
  }

  /* ---- P3.16a HASH ---- */
  if (cmd_eq(cmd, clen, "type")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'type' command");
    size_t b = 0;
    int tier = 0;
    ArEntry* e = ar_find_entry_ex(core, argv[1].p, argv[1].len, &b, &tier);
    if (!e)
      return reply_simple(c, "none", 4);
    const char* tn = ar_type_name(e->type);
    return reply_simple(c, tn, strlen(tn));
  }
  if (cmd_eq(cmd, clen, "hset")) {
    if (argc < 4 || ((argc - 2) % 2) != 0)
      return reply_err(c, "ERR wrong number of arguments for 'hset' command");
    int npairs = (argc - 2) / 2;
    const char* fields[64];
    size_t flens[64];
    const char* vals[64];
    size_t vlens[64];
    if (npairs > 64)
      return reply_err(c, "ERR too many fields");
    for (int i = 0; i < npairs; ++i) {
      fields[i] = argv[2 + 2 * i].p;
      flens[i] = argv[2 + 2 * i].len;
      vals[i] = argv[3 + 2 * i].p;
      vlens[i] = argv[3 + 2 * i].len;
    }
    int wt = 0;
    int added = ar_hash_hset(core, argv[1].p, argv[1].len, npairs, fields, flens,
                             vals, vlens, &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (added < 0)
      return reply_err(c, "ERR hset failed");
    repl_propagate(core, argv, argc);
    return reply_int(c, added);
  }
  if (cmd_eq(cmd, clen, "hget")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'hget' command");
    int wt = 0;
    size_t ol = 0;
    char* v = ar_hash_hget(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                           &ol, &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!v)
      return reply_null_bulk(c);
    int rc = reply_bulk(c, v, ol);
    free(v);
    return rc;
  }
  if (cmd_eq(cmd, clen, "hmget")) {
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'hmget' command");
    int wt = 0;
    ArEntry* e =
        ar_entry_get_typed(core, argv[1].p, argv[1].len, AR_TYPE_HASH, NULL, NULL,
                           &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc - 2);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    if (!e) {
      for (int i = 2; i < argc; ++i)
        if (reply_null_bulk(c) < 0)
          return -1;
      return 0;
    }
    for (int i = 2; i < argc; ++i) {
      size_t ol = 0;
      int wt2 = 0;
      char* v = ar_hash_hget(core, argv[1].p, argv[1].len, argv[i].p, argv[i].len,
                             &ol, &wt2);
      if (!v) {
        if (reply_null_bulk(c) < 0)
          return -1;
      } else {
        if (reply_bulk(c, v, ol) < 0) {
          free(v);
          return -1;
        }
        free(v);
      }
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "hgetall")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'hgetall' command");
    int wt = 0;
    ArEntry* e =
        ar_entry_get_typed(core, argv[1].p, argv[1].len, AR_TYPE_HASH, NULL, NULL,
                           &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (!e) {
      return wbuf_append(c, "*0\r\n", 4);
    }
    ArHash* h = (ArHash*)e->obj;
    int n = (int)(h->nfields * 2);
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    if (wbuf_append(c, hdr, (size_t)hn) < 0)
      return -1;
    for (size_t bi = 0; bi < h->nbuckets; ++bi) {
      for (ArHashField* f = h->buckets[bi]; f; f = f->next) {
        if (reply_bulk(c, f->field, f->flen) < 0)
          return -1;
        if (reply_bulk(c, f->val, f->vlen) < 0)
          return -1;
      }
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "hdel")) {
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'hdel' command");
    int nf = argc - 2;
    const char* fields[64];
    size_t flens[64];
    if (nf > 64)
      return reply_err(c, "ERR too many fields");
    for (int i = 0; i < nf; ++i) {
      fields[i] = argv[2 + i].p;
      flens[i] = argv[2 + i].len;
    }
    int wt = 0;
    int rem = ar_hash_hdel(core, argv[1].p, argv[1].len, nf, fields, flens, &wt);
    if (wt || rem < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rem > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, rem);
  }

  /* ---- SET type (SADD / SREM / SMEMBERS / SISMEMBER / SCARD / SPOP) ---- */
  if (cmd_eq(cmd, clen, "sadd")) {
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'sadd' command");
    int nm = argc - 2;
    if (nm > 64)
      return reply_err(c, "ERR too many members");
    const char* vals[64];
    size_t vlens[64];
    for (int i = 0; i < nm; ++i) {
      vals[i] = argv[2 + i].p;
      vlens[i] = argv[2 + i].len;
    }
    int wt = 0;
    int added = ar_set_sadd(core, argv[1].p, argv[1].len, nm, vals, vlens, &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (added < 0)
      return reply_err(c, "ERR sadd failed");
    if (added > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, added);
  }
  if (cmd_eq(cmd, clen, "srem")) {
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'srem' command");
    int nm = argc - 2;
    if (nm > 64)
      return reply_err(c, "ERR too many members");
    const char* vals[64];
    size_t vlens[64];
    for (int i = 0; i < nm; ++i) {
      vals[i] = argv[2 + i].p;
      vlens[i] = argv[2 + i].len;
    }
    int wt = 0;
    int rem = ar_set_srem(core, argv[1].p, argv[1].len, nm, vals, vlens, &wt);
    if (wt || rem < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rem > 0)
      repl_propagate(core, argv, argc);
    return reply_int(c, rem);
  }
  if (cmd_eq(cmd, clen, "sismember")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'sismember' command");
    int wt = 0;
    int hit = ar_set_sismember(core, argv[1].p, argv[1].len, argv[2].p,
                               argv[2].len, &wt);
    if (wt || hit < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, hit);
  }
  if (cmd_eq(cmd, clen, "scard")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'scard' command");
    int wt = 0;
    int64_t n = ar_set_scard(core, argv[1].p, argv[1].len, &wt);
    if (wt || n < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "sintercard")) {
    /* SINTERCARD numkeys key [key ...] [LIMIT limit] — how many members
     * the sets have in common. */
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'sintercard' command");
    char nbuf[32];
    if (argv[1].len == 0 || argv[1].len >= sizeof(nbuf))
      return reply_err(c, "ERR numkeys should be greater than 0");
    memcpy(nbuf, argv[1].p, argv[1].len);
    nbuf[argv[1].len] = '\0';
    char* end = NULL;
    long long numkeys = strtoll(nbuf, &end, 10);
    if (!end || *end != '\0' || numkeys <= 0)
      return reply_err(c, "ERR numkeys should be greater than 0");
    if (numkeys > argc - 2)
      return reply_err(c, "ERR Number of keys can't be greater than number of args");
    Arg sub[65];
    sub[0] = argv[0];
    for (int i = 0; i < numkeys; ++i)
      sub[i + 1] = argv[i + 2];
    char** out = NULL;
    size_t* outlens = NULL;
    int nout = 0;
    int rc = set_op_collect(core, "sinter", sub, (int)numkeys + 1, &out, &outlens,
                            &nout);
    if (rc == -1)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rc == -2)
      return reply_err(c, "ERR out of memory");
    for (int i = 0; i < nout; ++i)
      free(out[i]);
    free(out);
    free(outlens);
    core->ops++;
    return reply_int(c, nout);
  }
  if (cmd_eq(cmd, clen, "sinter") || cmd_eq(cmd, clen, "sunion") ||
      cmd_eq(cmd, clen, "sdiff")) {
    const char* op = cmd_eq(cmd, clen, "sinter")   ? "sinter"
                     : cmd_eq(cmd, clen, "sunion") ? "sunion"
                                                  : "sdiff";
    return set_op_reply(core, c, op, argv, argc);
  }
  if (cmd_eq(cmd, clen, "sinterstore") || cmd_eq(cmd, clen, "sunionstore") ||
      cmd_eq(cmd, clen, "sdiffstore")) {
    const char* op = cmd_eq(cmd, clen, "sinterstore")   ? "sinter"
                     : cmd_eq(cmd, clen, "sunionstore") ? "sunion"
                                                        : "sdiff";
    if (argc < 3) {
      char msg[80];
      snprintf(msg, sizeof(msg),
               "ERR wrong number of arguments for '%sstore' command", op);
      return reply_err(c, msg);
    }
    /* the destination is the first key, the sources follow; the helper
     * expects the command name in front of the keys */
    Arg sub[65];
    int nsub = argc - 2;
    if (nsub > 63)
      nsub = 63;
    sub[0] = argv[0];
    for (int i = 0; i < nsub; ++i)
      sub[i + 1] = argv[i + 2];
    char** out = NULL;
    size_t* outlens = NULL;
    int nout = 0;
    int rc = set_op_collect(core, op, sub, nsub + 1, &out, &outlens, &nout);
    if (rc == -1)
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (rc == -2)
      return reply_err(c, "ERR out of memory");
    /* the destination holds the result */
    int w = 0;
    ar_del_bin(core, argv[1].p, argv[1].len);
    for (int i = 0; i < nout; ++i) {
      const char* mem[1];
      size_t memlen[1];
      mem[0] = out[i];
      memlen[0] = outlens[i];
      if (ar_set_sadd(core, argv[1].p, argv[1].len, 1, mem, memlen, &w) < 0)
        break;
    }
    for (int i = 0; i < nout; ++i)
      free(out[i]);
    free(out);
    free(outlens);
    return reply_int(c, nout);
  }
  if (cmd_eq(cmd, clen, "smismember")) {
    /* SMISMEMBER key member [member ...] — 1 for every member that is in
     * the set, 0 for the ones that are not. */
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'smismember' command");
    int wt = 0;
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc - 2);
    int rc = 0;
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      rc = -1;
    } else {
      for (int i = 2; i < argc; ++i) {
        int in = 0;
        int got = ar_set_sismember(core, argv[1].p, argv[1].len, argv[i].p,
                                   argv[i].len, &wt);
        in = got;
        if (wt || got < 0) {
          rc = reply_err(
              c,
              "WRONGTYPE Operation against a key holding the wrong kind of value");
          break;
        }
        if (reply_int(c, in) < 0) {
          rc = -1;
          break;
        }
      }
    }
    core->ops++;
    return rc;
  }
  if (cmd_eq(cmd, clen, "smembers")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'smembers' command");
    int wt = 0;
    char** vals = NULL;
    size_t* vlens = NULL;
    int n = 0;
    int got = ar_set_smembers(core, argv[1].p, argv[1].len, &vals, &vlens, &n, &wt);
    if (wt || got < 0) {
      free(vals);
      free(vlens);
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    int rc = 0;
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      rc = -1;
    } else {
      for (int i = 0; i < n; ++i) {
        if (reply_bulk(c, vals[i], vlens[i]) < 0) {
          rc = -1;
          break;
        }
      }
    }
    for (int i = 0; i < n; ++i)
      free(vals[i]);
    free(vals);
    free(vlens);
    return rc;
  }
  if (cmd_eq(cmd, clen, "spop")) {
    if (argc < 2 || argc > 3)
      return reply_err(c, "ERR wrong number of arguments for 'spop' command");
    int wt = 0;
    char* out = NULL;
    size_t outlen = 0;
    int got;
    if (argc == 3)
      got = ar_set_spop(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                        &out, &outlen, &wt);
    else
      got = ar_set_spop(core, argv[1].p, argv[1].len, NULL, 0, &out, &outlen,
                        &wt);
    if (wt || got < 0) {
      free(out);
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    if (got == 0) {
      free(out);
      return reply_null_bulk(c);
    }
    /* Propagate as SREM: the popped member is specific, while a bare SPOP on
     * the replica would pop a different one. */
    {
      Arg sargv[3];
      sargv[0].p = "SREM";
      sargv[0].len = 4;
      sargv[1] = argv[1];
      sargv[2].p = out;
      sargv[2].len = outlen;
      repl_propagate(core, sargv, 3);
    }
    int rc = reply_bulk(c, out, outlen);
    free(out);
    return rc;
  }
  /* ---- STREAM type (XADD / XLEN / XRANGE / XREAD) ---- */
  if (cmd_eq(cmd, clen, "xadd")) {
    /* XADD key [NOMKSTREAM] [MAXLEN|MINID ...] <id> field value [field value ...]
     * Only the id and the field/value list are honoured; trimming options are
     * accepted and ignored (the stream is unbounded in this build). */
    int i = 2;
    int nomkstream = 0;
    while (i < argc) {
      if (cmd_eq(argv[i].p, argv[i].len, "nomkstream")) {
        nomkstream = 1;
        i++;
        continue;
      }
      if (cmd_eq(argv[i].p, argv[i].len, "maxlen") ||
          cmd_eq(argv[i].p, argv[i].len, "minid")) {
        i += 2;
        if (i < argc && argv[i].len && (argv[i].p[0] == '~' || argv[i].p[0] == '='))
          i++;
        continue;
      }
      if (cmd_eq(argv[i].p, argv[i].len, "limit"))
        break;
      break;
    }
    if (i >= argc)
      return reply_err(c, "ERR wrong number of arguments for 'xadd' command command");
    int auto_id = 0;
    uint64_t id_ms = 0, id_seq = 0;
    if (argv[i].len == 1 && argv[i].p[0] == '*') {
      auto_id = 1;
    } else if (ar_stream_parse_id(argv[i].p, argv[i].len, &id_ms, &id_seq) != 0) {
      return reply_err(c, "ERR Invalid stream ID specified as stream command argument");
    }
    i++;
    int nfields = argc - i;
    if (nfields <= 0 || (nfields % 2) != 0)
      return reply_err(c, "ERR wrong number of arguments for 'xadd' command command");
    int np = nfields / 2;
    if (np > 64)
      return reply_err(c, "ERR too many fields");
    const char* names[64];
    size_t nlens[64];
    const char* vals[64];
    size_t vlens[64];
    for (int k = 0; k < np; ++k) {
      names[k] = argv[i + 2 * k].p;
      nlens[k] = argv[i + 2 * k].len;
      vals[k] = argv[i + 2 * k + 1].p;
      vlens[k] = argv[i + 2 * k + 1].len;
    }
    int wt = 0;
    char idbuf[64];
    int r = ar_stream_xadd(core, argv[1].p, argv[1].len, auto_id, id_ms, id_seq,
                           np, names, nlens, vals, vlens, idbuf, sizeof(idbuf),
                           &wt);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (r == -2)
      return reply_err(c, "ERR The ID specified in XADD is equal or smaller than the target stream top item");
    if (r < 0) {
      if (nomkstream)
        return reply_null_bulk(c);
      return reply_err(c, "ERR xadd failed");
    }
    repl_propagate(core, argv, argc);
    return reply_bulk(c, idbuf, strlen(idbuf));
  }
  if (cmd_eq(cmd, clen, "xlen")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'xlen' command");
    int wt = 0;
    int64_t n = ar_stream_xlen(core, argv[1].p, argv[1].len, &wt);
    if (wt || n < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "xrange")) {
    /* XRANGE key start end [COUNT n] */
    if (argc < 4 || argc > 6)
      return reply_err(c, "ERR wrong number of arguments for 'xrange' command");
    uint64_t from_ms = 0, from_seq = 0, to_ms = 0, to_seq = 0;
    if (argv[2].len == 1 && argv[2].p[0] == '-') {
      from_ms = 0;
      from_seq = 0;
    } else if (ar_stream_parse_id(argv[2].p, argv[2].len, &from_ms, &from_seq) != 0) {
      return reply_err(c, "ERR Invalid stream ID specified as stream command argument");
    }
    if (argv[3].len == 1 && argv[3].p[0] == '+') {
      to_ms = UINT64_MAX;
      to_seq = UINT64_MAX;
    } else if (ar_stream_parse_id(argv[3].p, argv[3].len, &to_ms, &to_seq) != 0) {
      return reply_err(c, "ERR Invalid stream ID specified as stream command argument");
    }
    int64_t count = -1;
    if (argc == 6) {
      if (!cmd_eq(argv[4].p, argv[4].len, "count"))
        return reply_err(c, "ERR syntax error");
      char nbuf[32];
      if (argv[5].len == 0 || argv[5].len >= sizeof(nbuf))
        return reply_err(c, "ERR value is not an integer or out of range");
      memcpy(nbuf, argv[5].p, argv[5].len);
      nbuf[argv[5].len] = '\0';
      char* end = NULL;
      long long v = strtoll(nbuf, &end, 10);
      if (end == nbuf || *end != '\0' || v < 0)
        return reply_err(c, "ERR value is not an integer or out of range");
      count = v;
    }
    int wt = 0;
    ArStreamEntry** ents = NULL;
    int n = ar_stream_xrange(core, argv[1].p, argv[1].len, from_ms, from_seq,
                              to_ms, to_seq, count, &ents, &wt);
    if (wt || n < 0) {
      free(ents);
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", n);
    int rc = 0;
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      rc = -1;
    } else {
      for (int k = 0; k < n; ++k) {
        ArStreamEntry* ent = ents[k];
        char idbuf[64];
        int idn = ar_stream_format_id(ent->ms, ent->seq, idbuf, sizeof(idbuf));
        char ehdr[32];
        int ehn = snprintf(ehdr, sizeof(ehdr), "*2\r\n");
        if (idn < 0 || ehn < 0 || wbuf_append(c, ehdr, (size_t)ehn) < 0 ||
            reply_bulk(c, idbuf, (size_t)idn) < 0) {
          rc = -1;
          break;
        }
        char fhdr[32];
        int fhn = snprintf(fhdr, sizeof(fhdr), "*%d\r\n", (int)ent->nfields * 2);
        if (fhn < 0 || wbuf_append(c, fhdr, (size_t)fhn) < 0) {
          rc = -1;
          break;
        }
        for (ArStreamField* f = ent->fields; f; f = f->next) {
          if (reply_bulk(c, f->name, f->nlen) < 0 ||
              reply_bulk(c, f->val, f->vlen) < 0) {
            rc = -1;
            break;
          }
        }
        if (rc < 0)
          break;
      }
    }
    free(ents);
    return rc;
  }
  if (cmd_eq(cmd, clen, "xread")) {
    /* XREAD [COUNT n] STREAMS key... id...
     * Only the STREAMS form is honoured; BLOCK is not supported and the
     * reply is never empty for a stream that has entries after the id. */
    int i = 1;
    int64_t count = -1;
    while (i < argc && !cmd_eq(argv[i].p, argv[i].len, "streams")) {
      if (cmd_eq(argv[i].p, argv[i].len, "count")) {
        i++;
        if (i >= argc)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[i].len == 0 || argv[i].len >= sizeof(nbuf))
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[i].p, argv[i].len);
        nbuf[argv[i].len] = '\0';
        char* end = NULL;
        long long v = strtoll(nbuf, &end, 10);
        if (end == nbuf || *end != '\0' || v < 0)
          return reply_err(c, "ERR value is not an integer or out of range");
        count = v;
        i++;
        continue;
      }
      if (cmd_eq(argv[i].p, argv[i].len, "block")) {
        i += 2;
        continue;
      }
      return reply_err(c, "ERR syntax error");
    }
    if (i >= argc || !cmd_eq(argv[i].p, argv[i].len, "streams"))
      return reply_err(c, "ERR syntax error");
    i++;
    int nkeys = argc - i;
    if (nkeys <= 0 || (nkeys % 2) != 0)
      return reply_err(c, "ERR Unbalanced XREAD list of streams: for each stream key an ID or '$' must be specified.");
    int nk = nkeys / 2;
    if (nk > 16)
      return reply_err(c, "ERR too many streams");
    /* Build the reply incrementally: one [key, entries] pair per stream
     * that has entries after its id. */
    char* body = NULL;
    size_t blen = 0, bcap = 0;
    int nstreams = 0;
    for (int k = 0; k < nk; ++k) {
      const char* key = argv[i + k].p;
      size_t klen = argv[i + k].len;
      const char* idp = argv[i + nk + k].p;
      size_t idlen = argv[i + nk + k].len;
      uint64_t from_ms = 0, from_seq = 0;
      if (idlen == 1 && idp[0] == '$') {
        /* '$' means "only entries added after this call" — nothing yet. */
        continue;
      }
      if (ar_stream_parse_id(idp, idlen, &from_ms, &from_seq) != 0) {
        free(body);
        return reply_err(c, "ERR Invalid stream ID specified as stream command argument");
      }
      int wt = 0;
      ArStreamEntry** ents = NULL;
      int n = ar_stream_xrange(core, key, klen, from_ms, from_seq, UINT64_MAX,
                               UINT64_MAX, count, &ents, &wt);
      if (wt) {
        free(ents);
        free(body);
        return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
      }
      if (n <= 0) {
        free(ents);
        continue;
      }
      /* [ key, [ [id, [f, v, ...]], ... ] ] */
      size_t need = 64;
      for (int e = 0; e < n; ++e)
        need += 64 + ents[e]->nfields * 64;
      if (blen + need > bcap) {
        size_t nc = bcap ? bcap : 512;
        while (nc < blen + need)
          nc *= 2;
        char* nb = (char*)realloc(body, nc);
        if (!nb) {
          free(ents);
          free(body);
          return reply_err(c, "ERR out of memory");
        }
        body = nb;
        bcap = nc;
      }
      int hn = snprintf(body + blen, bcap - blen, "*2\r\n");
      blen += (size_t)hn;
      hn = snprintf(body + blen, bcap - blen, "$%zu\r\n", klen);
      blen += (size_t)hn;
      memcpy(body + blen, key, klen);
      blen += klen;
      body[blen++] = '\r';
      body[blen++] = '\n';
      hn = snprintf(body + blen, bcap - blen, "*%d\r\n", n);
      blen += (size_t)hn;
      for (int e = 0; e < n; ++e) {
        ArStreamEntry* ent = ents[e];
        char idbuf[64];
        int idn = ar_stream_format_id(ent->ms, ent->seq, idbuf, sizeof(idbuf));
        hn = snprintf(body + blen, bcap - blen, "*2\r\n$%d\r\n", idn);
        blen += (size_t)hn;
        memcpy(body + blen, idbuf, (size_t)idn);
        blen += (size_t)idn;
        body[blen++] = '\r';
        body[blen++] = '\n';
        hn = snprintf(body + blen, bcap - blen, "*%d\r\n",
                      (int)ent->nfields * 2);
        blen += (size_t)hn;
        for (ArStreamField* f = ent->fields; f; f = f->next) {
          hn = snprintf(body + blen, bcap - blen, "$%zu\r\n", f->nlen);
          blen += (size_t)hn;
          memcpy(body + blen, f->name, f->nlen);
          blen += f->nlen;
          body[blen++] = '\r';
          body[blen++] = '\n';
          hn = snprintf(body + blen, bcap - blen, "$%zu\r\n", f->vlen);
          blen += (size_t)hn;
          memcpy(body + blen, f->val, f->vlen);
          blen += f->vlen;
          body[blen++] = '\r';
          body[blen++] = '\n';
        }
      }
      nstreams++;
      free(ents);
    }
    if (nstreams == 0) {
      free(body);
      return wbuf_append(c, "*0\r\n", 4);
    }
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", nstreams);
    int rc = wbuf_append(c, hdr, (size_t)hn);
    if (rc == 0 && blen)
      rc = wbuf_append(c, body, blen);
    free(body);
    return rc;
  }
  if (cmd_eq(cmd, clen, "hexists")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'hexists' command");
    int wt = 0;
    int ex = ar_hash_hexists(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len,
                             &wt);
    if (wt || ex < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, ex);
  }
  if (cmd_eq(cmd, clen, "hlen")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'hlen' command");
    int wt = 0;
    int64_t n = ar_hash_hlen(core, argv[1].p, argv[1].len, &wt);
    if (wt || n < 0)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return reply_int(c, n);
  }
  if (cmd_eq(cmd, clen, "hincrby")) {
    if (argc != 4)
      return reply_err(c, "ERR wrong number of arguments for 'hincrby' command");
    char nbuf[32];
    if (argv[3].len == 0 || argv[3].len >= sizeof(nbuf))
      return reply_err(c, "ERR value is not an integer or out of range");
    memcpy(nbuf, argv[3].p, argv[3].len);
    nbuf[argv[3].len] = '\0';
    char* end = NULL;
    long long incr = strtoll(nbuf, &end, 10);
    if (end == nbuf || *end != '\0')
      return reply_err(c, "ERR value is not an integer or out of range");
    int wt = 0, ni = 0;
    int64_t v = ar_hash_hincrby(core, argv[1].p, argv[1].len, argv[2].p,
                                argv[2].len, (int64_t)incr, &wt, &ni);
    if (wt)
      return reply_err(c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    if (ni)
      return reply_err(c, "ERR hash value is not an integer");
    repl_propagate(core, argv, argc);
    return reply_int(c, v);
  }
  if (cmd_eq(cmd, clen, "hscan")) {
    /* HSCAN key cursor [MATCH pattern] [COUNT count] */
    if (argc < 3)
      return reply_err(c, "ERR wrong number of arguments for 'hscan' command");
    char cbuf[32];
    if (argv[2].len == 0 || argv[2].len >= sizeof(cbuf))
      return reply_err(c, "ERR invalid cursor");
    memcpy(cbuf, argv[2].p, argv[2].len);
    cbuf[argv[2].len] = '\0';
    char* end = NULL;
    unsigned long long cursor = strtoull(cbuf, &end, 10);
    if (!end || *end != '\0')
      return reply_err(c, "ERR invalid cursor");
    const char* pattern = NULL;
    size_t plen = 0;
    int count = 10;
    for (int i = 3; i < argc; ) {
      if (cmd_eq(argv[i].p, argv[i].len, "match")) {
        if (i + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        pattern = argv[i + 1].p;
        plen = argv[i + 1].len;
        i += 2;
      } else if (cmd_eq(argv[i].p, argv[i].len, "count")) {
        if (i + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[i + 1].len == 0 || argv[i + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[i + 1].p, argv[i + 1].len);
        nbuf[argv[i + 1].len] = '\0';
        char* e2 = NULL;
        long long cv = strtoll(nbuf, &e2, 10);
        if (!e2 || *e2 != '\0' || cv < 1)
          return reply_err(c, "ERR value is not an integer or out of range");
        if (cv > 10000)
          cv = 10000;
        count = (int)cv;
        i += 2;
      } else {
        return reply_err(c, "ERR syntax error");
      }
    }
    char** elems = NULL;
    size_t* elens = NULL;
    uint64_t next = 0;
    int wt = 0;
    size_t n = ar_hscan(core, argv[1].p, argv[1].len, (uint64_t)cursor, pattern,
                        plen, count, &elems, &elens, &next, &wt);
    if (wt) {
      ar_hscan_free(elems, elens, n);
      return reply_err(
          c, "WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    char hdr[64];
    int hn = snprintf(hdr, sizeof(hdr), "*2\r\n");
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      ar_hscan_free(elems, elens, n);
      return -1;
    }
    char ncur[32];
    int cn = snprintf(ncur, sizeof(ncur), "%llu", (unsigned long long)next);
    if (cn < 0 || reply_bulk(c, ncur, (size_t)cn) < 0) {
      ar_hscan_free(elems, elens, n);
      return -1;
    }
    hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", n);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      ar_hscan_free(elems, elens, n);
      return -1;
    }
    for (size_t i = 0; i < n; ++i) {
      if (reply_bulk(c, elems[i], elens[i]) < 0) {
        ar_hscan_free(elems, elens, n);
        return -1;
      }
    }
    ar_hscan_free(elems, elens, n);
    return 0;
  }


  /* ---- P3.17b Pub/Sub ---- */
  if (cmd_eq(cmd, clen, "subscribe")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'subscribe' command");
    for (int i = 1; i < argc; ++i) {
      int n = conn_add_sub(c, argv[i].p, argv[i].len);
      if (n < 0)
        return reply_err(c, "ERR subscribe failed");
      if (reply_pubsub_msg(c, "subscribe", 9, argv[i].p, argv[i].len, n) < 0)
        return -1;
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "unsubscribe")) {
    if (argc == 1) {
      /* unsubscribe all */
      while (c->nsubs > 0) {
        char* ch = c->sub_channels[0];
        size_t cl = c->sub_clens[0];
        /* copy name before delete */
        char* keep = ar_xmemdup(ch, cl);
        size_t kl = cl;
        int n = conn_del_sub(c, ch, cl);
        if (reply_pubsub_msg(c, "unsubscribe", 11, keep ? keep : "", keep ? kl : 0,
                             n) < 0) {
          free(keep);
          return -1;
        }
        free(keep);
      }
      return 0;
    }
    for (int i = 1; i < argc; ++i) {
      int n = conn_del_sub(c, argv[i].p, argv[i].len);
      if (reply_pubsub_msg(c, "unsubscribe", 11, argv[i].p, argv[i].len, n) < 0)
        return -1;
    }
    return 0;
  }
  if (cmd_eq(cmd, clen, "publish")) {
    if (argc != 3)
      return reply_err(c, "ERR wrong number of arguments for 'publish' command");
    int n = publish_local(core, argv[1].p, argv[1].len, argv[2].p, argv[2].len);
    return reply_int(c, n);
  }

  /* Tier-2 SCAN / KEYS — keyspace cursor iteration (all value types). */
  if (cmd_eq(cmd, clen, "scan")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'scan' command");
    char cbuf[32];
    if (argv[1].len == 0 || argv[1].len >= sizeof(cbuf))
      return reply_err(c, "ERR invalid cursor");
    memcpy(cbuf, argv[1].p, argv[1].len);
    cbuf[argv[1].len] = '\0';
    char* end = NULL;
    unsigned long long cursor = strtoull(cbuf, &end, 10);
    if (!end || *end != '\0')
      return reply_err(c, "ERR invalid cursor");
    const char* pattern = NULL;
    size_t plen = 0;
    int count = 10;
    for (int i = 2; i < argc; ) {
      if (cmd_eq(argv[i].p, argv[i].len, "match")) {
        if (i + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        pattern = argv[i + 1].p;
        plen = argv[i + 1].len;
        i += 2;
      } else if (cmd_eq(argv[i].p, argv[i].len, "count")) {
        if (i + 1 >= argc)
          return reply_err(c, "ERR syntax error");
        char nbuf[32];
        if (argv[i + 1].len == 0 || argv[i + 1].len >= sizeof(nbuf))
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[i + 1].p, argv[i + 1].len);
        nbuf[argv[i + 1].len] = '\0';
        char* e2 = NULL;
        long long cv = strtoll(nbuf, &e2, 10);
        if (!e2 || *e2 != '\0' || cv < 1)
          return reply_err(c, "ERR value is not an integer or out of range");
        if (cv > 10000)
          cv = 10000;
        count = (int)cv;
        i += 2;
      } else {
        return reply_err(c, "ERR syntax error");
      }
    }
    char** keys = NULL;
    size_t* klens = NULL;
    uint64_t next = 0;
    size_t n = ar_scan(core, (uint64_t)cursor, pattern, plen, count, &keys, &klens,
                       &next);
    char hdr[64];
    int hn = snprintf(hdr, sizeof(hdr), "*2\r\n");
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      ar_scan_free(keys, klens, n);
      return -1;
    }
    char ncur[32];
    int cn = snprintf(ncur, sizeof(ncur), "%llu", (unsigned long long)next);
    if (cn < 0 || reply_bulk(c, ncur, (size_t)cn) < 0) {
      ar_scan_free(keys, klens, n);
      return -1;
    }
    hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", n);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      ar_scan_free(keys, klens, n);
      return -1;
    }
    for (size_t i = 0; i < n; ++i) {
      if (reply_bulk(c, keys[i], klens[i]) < 0) {
        ar_scan_free(keys, klens, n);
        return -1;
      }
    }
    ar_scan_free(keys, klens, n);
    return 0;
  }
  if (cmd_eq(cmd, clen, "keys")) {
    if (argc != 2)
      return reply_err(c, "ERR wrong number of arguments for 'keys' command");
    char** keys = NULL;
    size_t* klens = NULL;
    size_t n = ar_keys(core, argv[1].p, argv[1].len, &keys, &klens);
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", n);
    if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0) {
      ar_scan_free(keys, klens, n);
      return -1;
    }
    for (size_t i = 0; i < n; ++i) {
      if (reply_bulk(c, keys[i], klens[i]) < 0) {
        ar_scan_free(keys, klens, n);
        return -1;
      }
    }
    ar_scan_free(keys, klens, n);
    return 0;
  }

  if (cmd_eq(cmd, clen, "slowlog")) {
    if (argc < 2)
      return reply_err(c, "ERR wrong number of arguments for 'slowlog' command");
    if (cmd_eq(argv[1].p, argv[1].len, "len")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'slowlog' command");
      return reply_int(c, core->slowlog_len);
    }
    if (cmd_eq(argv[1].p, argv[1].len, "reset")) {
      if (argc != 2)
        return reply_err(c, "ERR wrong number of arguments for 'slowlog' command");
      core->slowlog_len = 0;
      core->slowlog_head = 0;
      return reply_ok(c);
    }
    if (cmd_eq(argv[1].p, argv[1].len, "get")) {
      int want = core->slowlog_len;
      if (argc == 3) {
        char nbuf[32];
        if (argv[2].len == 0 || argv[2].len >= sizeof(nbuf))
          return reply_err(c, "ERR value is not an integer or out of range");
        memcpy(nbuf, argv[2].p, argv[2].len);
        nbuf[argv[2].len] = '\0';
        char* e2 = NULL;
        long long cv = strtoll(nbuf, &e2, 10);
        if (!e2 || *e2 != '\0' || cv < 0)
          return reply_err(c, "ERR value is not an integer or out of range");
        if (cv < want)
          want = (int)cv;
      } else if (argc != 2) {
        return reply_err(c, "ERR wrong number of arguments for 'slowlog' command");
      }
      int maxl = core->slowlog_max_len;
      if (maxl <= 0)
        maxl = AR_SLOWLOG_MAX;
      if (maxl > AR_SLOWLOG_MAX)
        maxl = AR_SLOWLOG_MAX;
      /* Newest first: head-1, head-2, ... */
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", want);
      if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
        return -1;
      for (int i = 0; i < want; ++i) {
        int idx = core->slowlog_head - 1 - i;
        while (idx < 0)
          idx += maxl;
        ArSlowEntry* e = &core->slowlog[idx % maxl];
        /* Redis: *4 id unix_ts duration argv-array (we omit client fields) */
        if (wbuf_append(c, "*4\r\n", 4) < 0)
          return -1;
        if (reply_int(c, (int64_t)e->id) < 0)
          return -1;
        if (reply_int(c, e->unix_ts) < 0)
          return -1;
        if (reply_int(c, (int64_t)e->duration_us) < 0)
          return -1;
        hn = snprintf(hdr, sizeof(hdr), "*%d\r\n", e->argc);
        if (hn < 0 || wbuf_append(c, hdr, (size_t)hn) < 0)
          return -1;
        for (int a = 0; a < e->argc; ++a) {
          if (reply_bulk(c, e->args[a], e->alens[a]) < 0)
            return -1;
        }
      }
      return 0;
    }
    return reply_err(c, "ERR unknown subcommand for 'slowlog'");
  }

  /* Unknown command: Redis names the command and lists its arguments:
   *   ERR unknown command 'foo', with args beginning with: 'a' 'b'
   * Build the reply by hand — the message is assembled from the raw argv. */
  {
    char msg[1024];
    int n = snprintf(msg, sizeof(msg), "ERR unknown command '%.*s', with args beginning with: ",
                     (int)clen, cmd);
    if (n < 0)
      return reply_err(c, "ERR unknown command");
    for (int a = 1; a < argc && n > 0 && (size_t)n < sizeof(msg); a++) {
      int w = snprintf(msg + n, sizeof(msg) - (size_t)n, "'%.*s' ",
                       (int)argv[a].len, argv[a].p);
      if (w < 0)
        break;
      n += w;
    }
    if ((size_t)n >= sizeof(msg))
      n = (int)sizeof(msg) - 1;
    return reply_err(c, msg);
  }
}


static int flush_writes(ArCore* core, ArConn* c) {
  while (c->woff < c->wlen) {
    ssize_t n;
    int want_read = 0;
    if (c->is_tls) {
      if (!c->ssl_hs_done) {
        int hs = ar_tls_handshake(core, c);
        if (hs < 0)
          return -1;
        if (hs == 0)
          return 0;
      }
      n = ar_tls_write(c, c->wbuf + c->woff, c->wlen - c->woff, &want_read);
      if (n < 0)
        return -1;
      if (n == 0) {
        c->want_write = want_read ? 0 : 1;
        struct epoll_event ev;
        ev.events = EPOLLIN | EPOLLET;
        if (!want_read)
          ev.events |= EPOLLOUT;
        ev.data.ptr = c;
        epoll_ctl(core->epfd, EPOLL_CTL_MOD, c->fd, &ev);
        return 0;
      }
    } else {
      n = write(c->fd, c->wbuf + c->woff, c->wlen - c->woff);
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          c->want_write = 1;
          struct epoll_event ev;
          ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
          ev.data.ptr = c;
          epoll_ctl(core->epfd, EPOLL_CTL_MOD, c->fd, &ev);
          return 0;
        }
        return -1;
      }
    }
    c->woff += (size_t)n;
  }
  c->wlen = 0;
  c->woff = 0;
  if (c->want_write) {
    c->want_write = 0;
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.ptr = c;
    epoll_ctl(core->epfd, EPOLL_CTL_MOD, c->fd, &ev);
  }
  if (c->should_close) {
    conn_close(core, c);
  }
  return 0;
}

static int process_reads(ArCore* core, ArConn* c) {
  /* Master→replica feed: ignore replica ACKs/noise on the write link. */
  if (c->is_replica) {
    c->rlen = 0;
    return flush_writes(core, c);
  }
  Arg argv[AR_MAX_ARGV];
  size_t pos = 0;
  while (pos < c->rlen) {
    int argc = 0;
    int is_inline = 0;
    int consumed = parse_command(c, c->rbuf, c->rlen, pos, argv, &argc, &is_inline);
    if (consumed == 0)
      break;
    if (consumed < 0) {
      if (consumed == AR_PARSE_ERR_UNBALANCED)
        reply_err(c, "ERR Protocol error: unbalanced quotes in request");
      else if (consumed == AR_PARSE_ERR_BIG)
        reply_err(c, "ERR Protocol error: too big inline request");
      else if (consumed == AR_PARSE_ERR_MBULK_LEN)
        reply_err(c, "ERR Protocol error: invalid multibulk length");
      else if (consumed == AR_PARSE_ERR_BULK_LEN)
        reply_err(c, "ERR Protocol error: invalid bulk length");
      else if (consumed == AR_PARSE_ERR_BAD_DOLLAR) {
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "ERR Protocol error: expected '$', got '%s'", c->perr);
        reply_err(c, msg);
      } else
        reply_err(c, "ERR Protocol error");
      c->should_close = 1;
      break;
    }
    /* An empty command (a blank inline line, or a *0 array) draws no reply
     * in Redis — skip it instead of answering. */
    if (argc == 0) {
      pos += (size_t)consumed;
      continue;
    }
    {
      uint64_t t0 = ar_now_us();
      if (c->is_master_link)
        core->repl_applying = 1;
      int dr = dispatch(core, c, argv, argc);
      if (c->is_master_link) {
        core->repl_applying = 0;
        /* Drop +OK etc. — master does not read replica replies as commands. */
        c->wlen = 0;
        c->woff = 0;
      }
      note_cmd_latency(core, ar_now_us() - t0, argv, argc);
      if (dr < 0) {
        c->should_close = 1;
        break;
      }
    }
    c->last_active_ms = ar_now_ms();
    pos += (size_t)consumed;
    if (c->should_close)
      break;
  }
  if (pos > 0) {
    size_t remain = c->rlen - pos;
    if (remain)
      memmove(c->rbuf, c->rbuf + pos, remain);
    c->rlen = remain;
  }
  return flush_writes(core, c);
}

static int handle_read(ArCore* core, ArConn* c) {
  if (c->is_tls && !c->ssl_hs_done) {
    int hs = ar_tls_handshake(core, c);
    if (hs < 0)
      return -1;
    if (hs == 0)
      return 0;
  }
  for (;;) {
    if (c->rlen == c->rcap) {
      size_t ncap = c->rcap * 2;
      if (ncap > 16 * 1024 * 1024) {
        c->should_close = 1;
        return -1;
      }
      char* p = (char*)realloc(c->rbuf, ncap);
      if (!p) {
        c->should_close = 1;
        return -1;
      }
      c->rbuf = p;
      c->rcap = ncap;
    }
    ssize_t n;
    if (c->is_tls) {
      int want_write = 0;
      n = ar_tls_read(c, c->rbuf + c->rlen, c->rcap - c->rlen, &want_write);
      if (n == -2) {
        conn_close(core, c);
        return 0;
      }
      if (n < 0)
        return -1;
      if (n == 0) {
        if (want_write) {
          c->want_write = 1;
          struct epoll_event ev;
          ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
          ev.data.ptr = c;
          epoll_ctl(core->epfd, EPOLL_CTL_MOD, c->fd, &ev);
        }
        break;
      }
      c->rlen += (size_t)n;
      continue;
    }
    n = read(c->fd, c->rbuf + c->rlen, c->rcap - c->rlen);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      return -1;
    }
    if (n == 0) {
      conn_close(core, c);
      return 0;
    }
    c->rlen += (size_t)n;
  }
  if (!c->in_use)
    return 0;
  return process_reads(core, c);
}

static int peer_is_loopback(const struct sockaddr_in* addr) {
  uint32_t a = ntohl(addr->sin_addr.s_addr);
  return (a >> 24) == 127;
}

static int accept_clients_on(ArCore* core, int listen_fd, int is_tls) {
  if (core->shutting_down || listen_fd < 0)
    return 0;
  for (;;) {
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int fd = accept(listen_fd, (struct sockaddr*)&addr, &alen);
    if (fd < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return 0;
      return -1;
    }
    /* P0.4 protected-mode: no password + non-loopback peer → refuse */
    int has_pass = core->requirepass && core->requirepass[0];
    if (core->protected_mode && !has_pass && !peer_is_loopback(&addr)) {
      if (!is_tls) {
        static const char denied[] =
            "-DENIED aura-redis is running in protected mode because "
            "protected-mode is enabled and no requirepass is set. Connect "
            "from loopback, set --requirepass, or --protected-mode no.\r\n";
        (void)!write(fd, denied, sizeof(denied) - 1);
      }
      close(fd);
      continue;
    }
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (connected_clients(core) >= core->maxclients) {
      if (!is_tls) {
        static const char full[] =
            "-ERR max number of clients reached\r\n";
        (void)!write(fd, full, sizeof(full) - 1);
      }
      close(fd);
      continue;
    }
    ArConn* c = conn_alloc(core, fd);
    if (!c) {
      if (!is_tls) {
        static const char full[] =
            "-ERR max number of clients reached\r\n";
        (void)!write(fd, full, sizeof(full) - 1);
      }
      close(fd);
      continue;
    }
    {
      char ip[INET_ADDRSTRLEN];
      if (!inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)))
        snprintf(ip, sizeof(ip), "?");
      snprintf(c->peer_addr, sizeof(c->peer_addr), "%s:%u", ip,
               (unsigned)ntohs(addr.sin_port));
      c->client_id = core->next_client_id++;
      if (core->next_client_id == 0)
        core->next_client_id = 1;
      c->ctime_ms = ar_now_ms();
      c->name[0] = '\0';
      c->last_cmd[0] = '\0';
    }
    if (is_tls) {
      if (ar_tls_accept_setup(core, c) < 0) {
        conn_close(core, c);
        continue;
      }
    }
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.ptr = c;
    if (epoll_ctl(core->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
      conn_close(core, c);
      continue;
    }
    if (is_tls) {
      /* Kick off non-blocking handshake (may complete immediately). */
      if (ar_tls_handshake(core, c) < 0) {
        conn_close(core, c);
        continue;
      }
    }
  }
}


void ar_net_shutdown(ArCore* core) {
  if (!core)
    return;
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    if (core->conns[i].in_use)
      conn_close(core, &core->conns[i]);
    free(core->conns[i].rbuf);
    free(core->conns[i].wbuf);
    core->conns[i].rbuf = NULL;
    core->conns[i].wbuf = NULL;
  }
  if (core->listen_fd >= 0) {
    close(core->listen_fd);
    core->listen_fd = -1;
  }
  if (core->tls_listen_fd >= 0) {
    if (core->epfd >= 0)
      epoll_ctl(core->epfd, EPOLL_CTL_DEL, core->tls_listen_fd, NULL);
    close(core->tls_listen_fd);
    core->tls_listen_fd = -1;
  }
  ar_tls_free_ctx(core);
  if (core->epfd >= 0) {
    close(core->epfd);
    core->epfd = -1;
  }
}

int ar_core_listen(ArCore* core, int port) {
  if (!core || port <= 0 || port > 65535)
    return 0;
  if (core->listen_fd >= 0)
    return 0;

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 0;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  set_nonblock(fd);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  if (!core->bind_addr[0])
    snprintf(core->bind_addr, sizeof(core->bind_addr), "127.0.0.1");
  if (inet_pton(AF_INET, core->bind_addr, &addr.sin_addr) != 1) {
    fprintf(stderr, "aura-redis: bad --bind %s\n", core->bind_addr);
    close(fd);
    return 0;
  }

  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(fd);
    return 0;
  }
  int backlog = core->tcp_backlog > 0 ? core->tcp_backlog : 512;
  if (listen(fd, backlog) < 0) {
    close(fd);
    return 0;
  }

  int ep = epoll_create1(0);
  if (ep < 0) {
    close(fd);
    return 0;
  }
  struct epoll_event ev;
  ev.events = EPOLLIN | EPOLLET;
  ev.data.ptr = AR_EPOLL_LISTEN_PLAIN;
  if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
    close(ep);
    close(fd);
    return 0;
  }

  core->listen_fd = fd;
  core->epfd = ep;
  core->tcp_port = port;
  core->quit = 0;
  core->shutting_down = 0;
  fprintf(stderr,
          "aura-redis-ffi listening on %s:%d (protected-mode=%s requirepass=%s; "
          "C epoll)\n",
          core->bind_addr, port, core->protected_mode ? "yes" : "no",
          (core->requirepass && core->requirepass[0]) ? "yes" : "no");
  fflush(stderr);
  return 1;
}



int ar_core_listen_tls(ArCore* core, int port) {
  if (!core || port <= 0 || port > 65535)
    return 0;
  if (!ar_tls_available()) {
    fprintf(stderr, "aura-redis: TLS requested but built without OpenSSL\n");
    return 0;
  }
  if (core->epfd < 0) {
    fprintf(stderr, "aura-redis: call ar_core_listen before ar_core_listen_tls\n");
    return 0;
  }
  if (core->tls_listen_fd >= 0)
    return 0;
  if (!ar_tls_setup_ctx(core))
    return 0;

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 0;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  set_nonblock(fd);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  if (!core->bind_addr[0])
    snprintf(core->bind_addr, sizeof(core->bind_addr), "127.0.0.1");
  if (inet_pton(AF_INET, core->bind_addr, &addr.sin_addr) != 1) {
    fprintf(stderr, "aura-redis: bad --bind %s\n", core->bind_addr);
    close(fd);
    return 0;
  }
  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    fprintf(stderr, "aura-redis: tls bind %s:%d failed\n", core->bind_addr, port);
    close(fd);
    return 0;
  }
  int backlog = core->tcp_backlog > 0 ? core->tcp_backlog : 512;
  if (listen(fd, backlog) < 0) {
    close(fd);
    return 0;
  }
  struct epoll_event ev;
  ev.events = EPOLLIN | EPOLLET;
  ev.data.ptr = AR_EPOLL_LISTEN_TLS;
  if (epoll_ctl(core->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
    close(fd);
    return 0;
  }
  core->tls_listen_fd = fd;
  core->tls_port = port;
  fprintf(stderr,
          "aura-redis-ffi TLS listening on %s:%d (cert=%s)\n",
          core->bind_addr, port, core->tls_cert_file);
  fflush(stderr);
  return 1;
}

/* P1.12: close idle clients past timeout_sec (0 = disabled). */
static void close_idle_clients(ArCore* core) {
  if (!core || core->timeout_sec <= 0)
    return;
  uint64_t now = ar_now_ms();
  uint64_t limit = (uint64_t)core->timeout_sec * 1000ull;
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    ArConn* c = &core->conns[i];
    if (!c->in_use)
      continue;
    if (c->is_replica || c->is_master_link)
      continue;
    if (c->last_active_ms && now > c->last_active_ms &&
        (now - c->last_active_ms) >= limit) {
      conn_close(core, c);
    }
  }
}

static int serve_once(ArCore* core, int timeout_ms) {
  /* P0.3: active expire between epoll wakes (also on idle timeout). */
  if (core->keys_with_ttl)
    ar_core_active_expire(core, 16);
  ar_rdb_poll_bgsave(core);
  close_idle_clients(core);
  struct epoll_event events[AR_MAX_EVENTS];
  int n = epoll_wait(core->epfd, events, AR_MAX_EVENTS, timeout_ms);
  if (n < 0) {
    if (errno == EINTR)
      return 0;
    return -1;
  }
  for (int i = 0; i < n; ++i) {
    ArConn* c = (ArConn*)events[i].data.ptr;
    if (c == AR_EPOLL_LISTEN_PLAIN) {
      accept_clients_on(core, core->listen_fd, 0);
      continue;
    }
    if (c == AR_EPOLL_LISTEN_TLS) {
      accept_clients_on(core, core->tls_listen_fd, 1);
      continue;
    }
    if (!c->in_use)
      continue;
    uint32_t ev = events[i].events;
    if (ev & (EPOLLERR | EPOLLHUP)) {
      conn_close(core, c);
      continue;
    }
    if (ev & EPOLLIN) {
      if (handle_read(core, c) < 0)
        conn_close(core, c);
    }
    if (c->in_use && (ev & EPOLLOUT)) {
      if (flush_writes(core, c) < 0)
        conn_close(core, c);
    }
  }
  return 0;
}

static void stop_accepting(ArCore* core) {
  if (!core)
    return;
  if (core->listen_fd >= 0) {
    epoll_ctl(core->epfd, EPOLL_CTL_DEL, core->listen_fd, NULL);
    close(core->listen_fd);
    core->listen_fd = -1;
  }
  if (core->tls_listen_fd >= 0) {
    epoll_ctl(core->epfd, EPOLL_CTL_DEL, core->tls_listen_fd, NULL);
    close(core->tls_listen_fd);
    core->tls_listen_fd = -1;
  }
}

/* Flush pending replies then close clients; hard-timeout closes remainder. */
static void drain_clients(ArCore* core, int timeout_ms) {
  uint64_t deadline = ar_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
  for (;;) {
    int pending_write = 0;
    for (int i = 0; i < AR_MAX_CONN; ++i) {
      ArConn* c = &core->conns[i];
      if (!c->in_use)
        continue;
      if (c->woff < c->wlen) {
        pending_write = 1;
        if (flush_writes(core, c) < 0)
          conn_close(core, c);
      } else {
        conn_close(core, c);
      }
    }
    if (!pending_write)
      break;
    if (timeout_ms <= 0 || ar_now_ms() >= deadline)
      break;
    if (core->epfd >= 0)
      serve_once(core, 50);
  }
  for (int i = 0; i < AR_MAX_CONN; ++i) {
    if (core->conns[i].in_use)
      conn_close(core, &core->conns[i]);
  }
}

int ar_core_serve_ms(ArCore* core, int ms) {
  if (!core ||
      (core->listen_fd < 0 && core->tls_listen_fd < 0 && !core->shutting_down))
    return -1;
  if (core->quit && !core->shutting_down)
    return 1;
  if (core->epfd < 0)
    return core->quit ? 1 : -1;
  int rc = serve_once(core, ms < 0 ? -1 : ms);
  if (rc < 0)
    return -1;
  return core->quit ? 1 : 0;
}

int ar_core_serve_forever(ArCore* core) {
  if (!core || core->listen_fd < 0)
    return -1;
  while (!core->quit) {
    if (serve_once(core, 1000) < 0)
      return -1;
  }
  /* P0.5: stop accept, drain writes (2s), close, exit cleanly */
  core->shutting_down = 1;
  stop_accepting(core);
  drain_clients(core, 2000);
  fprintf(stderr, "aura-redis: graceful shutdown complete\n");
  fflush(stderr);
  return 0;
}

static ArCore* g_signal_core = NULL;

static void ar_on_signal(int sig) {
  (void)sig;
  if (g_signal_core) {
    g_signal_core->quit = 1;
    g_signal_core->shutting_down = 1;
  }
}

void ar_core_install_signal_handlers(ArCore* core) {
  g_signal_core = core;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = ar_on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);
}

