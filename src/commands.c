/* commands.c - command table and implementations.
 *
 * Each command reads its arguments from c->cmd.argv, writes a RESP reply into
 * c->reply, and calls propagate() for anything that changes the dataset so
 * the AOF can replay it. Commands with relative times (SET EX, EXPIRE) are
 * rewritten to absolute PEXPIREAT so a replay later reproduces the same
 * deadline instead of extending it. */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "mem.h"
#include "server.h"

#define ARGC (c->cmd.argc)
#define ARG(i) (c->cmd.argv[(i)])
#define OUT (&c->reply)

#define MAX_STRING_LEN (512u * 1024 * 1024)

static const char *ERR_WRONGTYPE =
    "WRONGTYPE Operation against a key holding the wrong kind of value";
static const char *ERR_NOT_INT = "ERR value is not an integer or out of range";
static const char *ERR_SYNTAX = "ERR syntax error";
static const char *ERR_OVERFLOW = "ERR increment or decrement would overflow";

static void reply_err(client_t *c, const char *msg) { resp_error(OUT, "%s", msg); }

static void reply_arity(client_t *c) {
    resp_error(OUT, "ERR wrong number of arguments for '%.*s' command", (int)ARG(0).len,
               ARG(0).ptr);
}

static int parse_ll(client_t *c, slice_t a, long long *out) {
    if (string2ll(a.ptr, a.len, out)) return 1;
    reply_err(c, ERR_NOT_INT);
    return 0;
}

static void propagate_argv(server_t *s, client_t *c) { propagate(s, ARGC, c->cmd.argv); }

static void propagate_pexpireat(server_t *s, slice_t key, int64_t when) {
    char num[32];
    size_t n = ll2string(num, sizeof(num), when);
    slice_t argv[3] = {SLICE_LIT("PEXPIREAT"), key, {num, n}};
    propagate(s, 3, argv);
}

static obj_t *lookup(server_t *s, slice_t key) { return db_lookup(&s->db, key, s->cmd_time_ms); }

/* Look up a key that must be a string (or missing). Replies WRONGTYPE and
 * sets *bad if it holds another type. */
static obj_t *lookup_string(server_t *s, client_t *c, slice_t key, int *bad) {
    obj_t *o = lookup(s, key);
    *bad = 0;
    if (o && o->type != OBJ_STRING) {
        reply_err(c, ERR_WRONGTYPE);
        *bad = 1;
        return NULL;
    }
    return o;
}

static obj_t *lookup_list(server_t *s, client_t *c, slice_t key, int *bad) {
    obj_t *o = lookup(s, key);
    *bad = 0;
    if (o && o->type != OBJ_LIST) {
        reply_err(c, ERR_WRONGTYPE);
        *bad = 1;
        return NULL;
    }
    return o;
}

/* ---------------------------------------------------------------- connection */

static void cmd_ping(server_t *s, client_t *c) {
    (void)s;
    if (ARGC > 2) {
        reply_arity(c);
        return;
    }
    if (ARGC == 2)
        resp_bulk(OUT, ARG(1).ptr, ARG(1).len);
    else
        resp_simple(OUT, "PONG");
}

static void cmd_echo(server_t *s, client_t *c) {
    (void)s;
    resp_bulk(OUT, ARG(1).ptr, ARG(1).len);
}

static void cmd_quit(server_t *s, client_t *c) {
    (void)s;
    resp_simple(OUT, "OK");
    c->flags |= CLIENT_CLOSE_AFTER_REPLY;
}

static void cmd_select(server_t *s, client_t *c) {
    (void)s;
    long long idx;
    if (!parse_ll(c, ARG(1), &idx)) return;
    if (idx != 0) {
        reply_err(c, "ERR DB index is out of range");
        return;
    }
    resp_simple(OUT, "OK");
}

static void cmd_shutdown(server_t *s, client_t *c) {
    log_msg(LOG_INFO, "SHUTDOWN requested by client %s", c->addr);
    s->shutdown_requested = 1;
    c->flags |= CLIENT_CLOSE_ASAP;
}

static void cmd_command(server_t *s, client_t *c) {
    if (ARGC >= 2 && slice_eq_ci(ARG(1), "count")) {
        resp_int(OUT, (long long)dict_size(s->commands));
        return;
    }
    /* redis-cli asks for COMMAND DOCS on startup; an empty reply is fine. */
    resp_array(OUT, 0);
}

/* -------------------------------------------------------------------- server */

static void cmd_config(server_t *s, client_t *c) {
    if (!slice_eq_ci(ARG(1), "get")) {
        resp_error(OUT, "ERR CONFIG %.*s is not supported", (int)ARG(1).len, ARG(1).ptr);
        return;
    }
    if (ARGC != 3) {
        reply_arity(c);
        return;
    }
    char port[16], maxclients[16], timeout[16];
    snprintf(port, sizeof(port), "%d", s->port);
    snprintf(maxclients, sizeof(maxclients), "%d", s->maxclients);
    snprintf(timeout, sizeof(timeout), "%d", s->timeout_sec);
    const char *params[][2] = {
        {"bind", s->bind},
        {"port", port},
        {"maxclients", maxclients},
        {"timeout", timeout},
        {"appendonly", s->aof.enabled ? "yes" : "no"},
        {"appendfsync", aof_fsync_name(s->aof.fsync_policy)},
        {"appendfilename", s->aof.filename},
        {"save", ""},
        {"databases", "1"},
    };
    size_t nparams = sizeof(params) / sizeof(params[0]);
    size_t matches = 0;
    for (size_t i = 0; i < nparams; i++)
        if (glob_match(ARG(2).ptr, ARG(2).len, params[i][0], strlen(params[i][0]), 1)) matches++;
    resp_array(OUT, matches * 2);
    for (size_t i = 0; i < nparams; i++) {
        if (!glob_match(ARG(2).ptr, ARG(2).len, params[i][0], strlen(params[i][0]), 1)) continue;
        resp_bulk_str(OUT, params[i][0]);
        resp_bulk_str(OUT, params[i][1]);
    }
}

static int want_section(client_t *c, const char *name) {
    if (ARGC < 2) return 1;
    for (size_t i = 1; i < ARGC; i++)
        if (slice_eq_ci(ARG(i), name) || slice_eq_ci(ARG(i), "all") ||
            slice_eq_ci(ARG(i), "everything") || slice_eq_ci(ARG(i), "default"))
            return 1;
    return 0;
}

static void cmd_info(server_t *s, client_t *c) {
    buf_t b;
    buf_init(&b);
    int64_t now = mstime();
    if (want_section(c, "server")) {
        buf_appendf(&b,
                    "# Server\r\nkivi_version:%s\r\nredis_version:7.0.0\r\nprocess_id:%d\r\n"
                    "tcp_port:%d\r\nuptime_in_seconds:%lld\r\nhz:%d\r\n\r\n",
                    KIVI_VERSION, (int)getpid(), s->port, (long long)(now - s->start_ms) / 1000,
                    s->hz);
    }
    if (want_section(c, "clients"))
        buf_appendf(&b, "# Clients\r\nconnected_clients:%zu\r\nmaxclients:%d\r\n\r\n", s->nclients,
                    s->maxclients);
    if (want_section(c, "memory")) {
        char human[32];
        bytes_human(human, sizeof(human), mem_used());
        buf_appendf(&b, "# Memory\r\nused_memory:%zu\r\nused_memory_human:%s\r\n\r\n", mem_used(),
                    human);
    }
    if (want_section(c, "persistence")) {
        aof_t *a = &s->aof;
        buf_appendf(&b,
                    "# Persistence\r\naof_enabled:%d\r\naof_fsync:%s\r\n"
                    "aof_rewrite_in_progress:%d\r\naof_rewrites:%llu\r\n"
                    "aof_last_bgrewrite_status:%s\r\naof_last_write_status:%s\r\n"
                    "aof_current_size:%lld\r\naof_base_size:%lld\r\n\r\n",
                    a->enabled, aof_fsync_name(a->fsync_policy), a->child_pid != -1,
                    (unsigned long long)a->rewrites, a->last_rewrite_ok ? "ok" : "err",
                    a->write_error ? "err" : "ok", a->current_size, a->base_size);
    }
    if (want_section(c, "stats"))
        buf_appendf(&b,
                    "# Stats\r\ntotal_connections_received:%llu\r\n"
                    "total_commands_processed:%llu\r\nrejected_connections:%llu\r\n"
                    "expired_keys:%llu\r\n\r\n",
                    (unsigned long long)s->stat_connections, (unsigned long long)s->stat_commands,
                    (unsigned long long)s->stat_rejected, (unsigned long long)s->db.stat_expired);
    if (want_section(c, "keyspace")) {
        buf_appendstr(&b, "# Keyspace\r\n");
        if (db_size(&s->db))
            buf_appendf(&b, "db0:keys=%zu,expires=%zu\r\n", db_size(&s->db),
                        db_expires_size(&s->db));
    }
    resp_bulk(OUT, b.data ? b.data : "", b.len);
    buf_free(&b);
}

static void cmd_dbsize(server_t *s, client_t *c) { resp_int(OUT, (long long)db_size(&s->db)); }

static void cmd_flushall(server_t *s, client_t *c) {
    if (ARGC > 2 || (ARGC == 2 && !slice_eq_ci(ARG(1), "sync") && !slice_eq_ci(ARG(1), "async"))) {
        reply_err(c, ERR_SYNTAX);
        return;
    }
    db_flush(&s->db);
    slice_t argv[1] = {SLICE_LIT("FLUSHALL")};
    propagate(s, 1, argv);
    resp_simple(OUT, "OK");
}

static void cmd_bgrewriteaof(server_t *s, client_t *c) {
    const char *err = NULL;
    if (aof_rewrite_start(s, &err) != 0) {
        reply_err(c, err);
        return;
    }
    resp_simple(OUT, "Background append only file rewriting started");
}

/* ---------------------------------------------------------------- keyspace */

static void cmd_keys(server_t *s, client_t *c) {
    slice_t pat = ARG(1);
    size_t cap = 16, n = 0;
    dict_entry_t **matches = xmalloc(cap * sizeof(*matches));
    dict_iter_t it;
    dict_iter_init(&it, s->db.keys);
    dict_entry_t *e;
    int all = pat.len == 1 && pat.ptr[0] == '*';
    while ((e = dict_next(&it))) {
        if (!all && !glob_match(pat.ptr, pat.len, e->key, e->klen, 0)) continue;
        if (db_is_expired(&s->db, (slice_t){e->key, e->klen}, s->cmd_time_ms)) continue;
        if (n == cap) {
            cap *= 2;
            matches = xrealloc(matches, cap * sizeof(*matches));
        }
        matches[n++] = e;
    }
    dict_iter_release(&it);
    resp_array(OUT, n);
    for (size_t i = 0; i < n; i++) resp_bulk(OUT, matches[i]->key, matches[i]->klen);
    xfree(matches);
}

static void cmd_exists(server_t *s, client_t *c) {
    long long count = 0;
    for (size_t i = 1; i < ARGC; i++)
        if (lookup(s, ARG(i))) count++;
    resp_int(OUT, count);
}

static void cmd_del(server_t *s, client_t *c) {
    long long count = 0;
    for (size_t i = 1; i < ARGC; i++) {
        if (db_is_expired(&s->db, ARG(i), s->cmd_time_ms)) {
            lookup(s, ARG(i)); /* expire it; it does not count as deleted */
            continue;
        }
        if (db_delete(&s->db, ARG(i))) count++;
    }
    if (count) propagate_argv(s, c);
    resp_int(OUT, count);
}

static void cmd_type(server_t *s, client_t *c) {
    obj_t *o = lookup(s, ARG(1));
    resp_simple(OUT, o ? obj_type_name(o) : "none");
}

static void cmd_rename(server_t *s, client_t *c) {
    slice_t src = ARG(1), dst = ARG(2);
    if (!lookup(s, src)) {
        reply_err(c, "ERR no such key");
        return;
    }
    if (src.len == dst.len && memcmp(src.ptr, dst.ptr, src.len) == 0) {
        resp_simple(OUT, "OK");
        return;
    }
    int64_t when = db_get_expire(&s->db, src);
    void *val = NULL;
    dict_take(s->db.keys, src.ptr, src.len, &val);
    db_remove_expire(&s->db, src);
    db_set(&s->db, dst, val, 0);
    if (when >= 0) db_set_expire(&s->db, dst, when);
    propagate_argv(s, c);
    resp_simple(OUT, "OK");
}

/* ------------------------------------------------------------------ strings */

static void cmd_set(server_t *s, client_t *c) {
    slice_t key = ARG(1), val = ARG(2);
    int nx = 0, xx = 0, get = 0, keepttl = 0;
    int64_t expire_at = -1;
    for (size_t i = 3; i < ARGC; i++) {
        slice_t a = ARG(i);
        int is_ex = slice_eq_ci(a, "ex"), is_px = slice_eq_ci(a, "px");
        if (slice_eq_ci(a, "nx")) {
            nx = 1;
        } else if (slice_eq_ci(a, "xx")) {
            xx = 1;
        } else if (slice_eq_ci(a, "get")) {
            get = 1;
        } else if (slice_eq_ci(a, "keepttl")) {
            keepttl = 1;
        } else if ((is_ex || is_px) && i + 1 < ARGC && expire_at == -1) {
            long long v, ms;
            if (!parse_ll(c, ARG(++i), &v)) return;
            if (v <= 0) {
                reply_err(c, "ERR invalid expire time in 'set' command");
                return;
            }
            if (__builtin_mul_overflow(v, is_ex ? 1000LL : 1LL, &ms) ||
                __builtin_add_overflow(ms, (long long)s->cmd_time_ms, &ms)) {
                reply_err(c, "ERR invalid expire time in 'set' command");
                return;
            }
            expire_at = ms;
        } else {
            {
                reply_err(c, ERR_SYNTAX);
                return;
            }
        }
    }
    if ((nx && xx) || (keepttl && expire_at != -1)) {
        reply_err(c, ERR_SYNTAX);
        return;
    }

    obj_t *old = lookup(s, key);
    if (get && old && old->type != OBJ_STRING) {
        reply_err(c, ERR_WRONGTYPE);
        return;
    }
    if (get) {
        if (old)
            resp_bulk(OUT, old->v.str.ptr, old->v.str.len);
        else
            resp_null(OUT);
    }
    if ((nx && old) || (xx && !old)) {
        if (!get) resp_null(OUT);
        return;
    }
    db_set(&s->db, key, obj_new_string(val.ptr, val.len), keepttl);
    if (expire_at != -1) db_set_expire(&s->db, key, expire_at);
    if (!get) resp_simple(OUT, "OK");

    slice_t argv[4] = {SLICE_LIT("SET"), key, val, SLICE_LIT("KEEPTTL")};
    propagate(s, keepttl ? 4 : 3, argv);
    if (expire_at != -1) propagate_pexpireat(s, key, expire_at);
}

static void cmd_get(server_t *s, client_t *c) {
    int bad;
    obj_t *o = lookup_string(s, c, ARG(1), &bad);
    if (bad) return;
    if (o)
        resp_bulk(OUT, o->v.str.ptr, o->v.str.len);
    else
        resp_null(OUT);
}

static void cmd_mget(server_t *s, client_t *c) {
    resp_array(OUT, ARGC - 1);
    for (size_t i = 1; i < ARGC; i++) {
        obj_t *o = lookup(s, ARG(i));
        if (o && o->type == OBJ_STRING)
            resp_bulk(OUT, o->v.str.ptr, o->v.str.len);
        else
            resp_null(OUT);
    }
}

static void cmd_mset(server_t *s, client_t *c) {
    if (ARGC % 2 == 0) {
        reply_arity(c);
        return;
    }
    for (size_t i = 1; i < ARGC; i += 2)
        db_set(&s->db, ARG(i), obj_new_string(ARG(i + 1).ptr, ARG(i + 1).len), 0);
    propagate_argv(s, c);
    resp_simple(OUT, "OK");
}

static void incr_generic(server_t *s, client_t *c, long long delta) {
    int bad;
    obj_t *o = lookup_string(s, c, ARG(1), &bad);
    if (bad) return;
    long long cur = 0, next;
    if (o && !string2ll(o->v.str.ptr, o->v.str.len, &cur)) {
        reply_err(c, ERR_NOT_INT);
        return;
    }
    if (__builtin_add_overflow(cur, delta, &next)) {
        reply_err(c, ERR_OVERFLOW);
        return;
    }
    char num[32];
    size_t n = ll2string(num, sizeof(num), next);
    if (o)
        obj_string_set(o, num, n); /* keeps any TTL */
    else
        db_add(&s->db, ARG(1), obj_new_string(num, n));
    propagate_argv(s, c);
    resp_int(OUT, next);
}

static void cmd_incr(server_t *s, client_t *c) { incr_generic(s, c, 1); }
static void cmd_decr(server_t *s, client_t *c) { incr_generic(s, c, -1); }

static void cmd_incrby(server_t *s, client_t *c) {
    long long d;
    if (parse_ll(c, ARG(2), &d)) incr_generic(s, c, d);
}

static void cmd_decrby(server_t *s, client_t *c) {
    long long d;
    if (!parse_ll(c, ARG(2), &d)) return;
    if (d == LLONG_MIN) {
        reply_err(c, "ERR decrement would overflow");
        return;
    }
    incr_generic(s, c, -d);
}

static void cmd_append(server_t *s, client_t *c) {
    int bad;
    obj_t *o = lookup_string(s, c, ARG(1), &bad);
    if (bad) return;
    slice_t v = ARG(2);
    if (o) {
        if (o->v.str.len + v.len > MAX_STRING_LEN) {
            reply_err(c, "ERR string exceeds maximum allowed size (512MB)");
            return;
        }
        obj_string_append(o, v.ptr, v.len);
    } else {
        o = obj_new_string(v.ptr, v.len);
        db_add(&s->db, ARG(1), o);
    }
    propagate_argv(s, c);
    resp_int(OUT, (long long)o->v.str.len);
}

static void cmd_strlen(server_t *s, client_t *c) {
    int bad;
    obj_t *o = lookup_string(s, c, ARG(1), &bad);
    if (!bad) resp_int(OUT, o ? (long long)o->v.str.len : 0);
}

/* ------------------------------------------------------------------ expiry */

/* EXPIRE/PEXPIRE/EXPIREAT/PEXPIREAT. base is 0 for absolute variants. */
static void expire_generic(server_t *s, client_t *c, int64_t base, int unit_seconds) {
    slice_t key = ARG(1);
    long long v, when;
    if (!parse_ll(c, ARG(2), &v)) return;
    if (__builtin_mul_overflow(v, unit_seconds ? 1000LL : 1LL, &when) ||
        __builtin_add_overflow(when, (long long)base, &when)) {
        resp_error(OUT, "ERR invalid expire time in '%.*s' command", (int)ARG(0).len, ARG(0).ptr);
        return;
    }
    if (!lookup(s, key)) {
        resp_int(OUT, 0);
        return;
    }
    if (when <= s->cmd_time_ms && !s->db.loading) {
        /* A deadline in the past deletes the key right away. */
        db_delete(&s->db, key);
        slice_t argv[2] = {SLICE_LIT("DEL"), key};
        propagate(s, 2, argv);
    } else {
        db_set_expire(&s->db, key, when);
        propagate_pexpireat(s, key, when);
    }
    resp_int(OUT, 1);
}

static void cmd_expire(server_t *s, client_t *c) { expire_generic(s, c, s->cmd_time_ms, 1); }
static void cmd_pexpire(server_t *s, client_t *c) { expire_generic(s, c, s->cmd_time_ms, 0); }
static void cmd_expireat(server_t *s, client_t *c) { expire_generic(s, c, 0, 1); }
static void cmd_pexpireat(server_t *s, client_t *c) { expire_generic(s, c, 0, 0); }

static void ttl_generic(server_t *s, client_t *c, int ms) {
    if (!lookup(s, ARG(1))) {
        resp_int(OUT, -2);
        return;
    }
    int64_t when = db_get_expire(&s->db, ARG(1));
    if (when < 0) {
        resp_int(OUT, -1);
        return;
    }
    int64_t left = when - s->cmd_time_ms;
    if (left < 0) left = 0;
    resp_int(OUT, ms ? left : (left + 500) / 1000);
}

static void cmd_ttl(server_t *s, client_t *c) { ttl_generic(s, c, 0); }
static void cmd_pttl(server_t *s, client_t *c) { ttl_generic(s, c, 1); }

static void cmd_persist(server_t *s, client_t *c) {
    if (!lookup(s, ARG(1)) || !db_remove_expire(&s->db, ARG(1))) {
        resp_int(OUT, 0);
        return;
    }
    propagate_argv(s, c);
    resp_int(OUT, 1);
}

/* -------------------------------------------------------------------- lists */

static void push_generic(server_t *s, client_t *c, int head) {
    int bad;
    obj_t *o = lookup_list(s, c, ARG(1), &bad);
    if (bad) return;
    if (!o) {
        o = obj_new_list();
        db_add(&s->db, ARG(1), o);
    }
    for (size_t i = 2; i < ARGC; i++) {
        if (head)
            list_push_head(o->v.list, ARG(i).ptr, ARG(i).len);
        else
            list_push_tail(o->v.list, ARG(i).ptr, ARG(i).len);
    }
    propagate_argv(s, c);
    resp_int(OUT, (long long)list_len(o->v.list));
}

static void cmd_lpush(server_t *s, client_t *c) { push_generic(s, c, 1); }
static void cmd_rpush(server_t *s, client_t *c) { push_generic(s, c, 0); }

static void pop_generic(server_t *s, client_t *c, int head) {
    if (ARGC > 3) {
        reply_arity(c);
        return;
    }
    long long count = 1;
    int with_count = ARGC == 3;
    if (with_count) {
        if (!string2ll(ARG(2).ptr, ARG(2).len, &count) || count < 0) {
            reply_err(c, "ERR value is out of range, must be positive");
            return;
        }
    }
    int bad;
    obj_t *o = lookup_list(s, c, ARG(1), &bad);
    if (bad) return;
    if (!o) {
        if (with_count)
            resp_null_array(OUT);
        else
            resp_null(OUT);
        return;
    }
    list_t *l = o->v.list;
    size_t n = (size_t)count < list_len(l) ? (size_t)count : list_len(l);
    if (with_count) resp_array(OUT, n);
    for (size_t i = 0; i < n; i++) {
        litem_t item;
        if (head)
            list_pop_head(l, &item);
        else
            list_pop_tail(l, &item);
        resp_bulk(OUT, item.ptr, item.len);
        xfree(item.ptr);
    }
    if (n) propagate_argv(s, c);
    if (list_len(l) == 0) db_delete(&s->db, ARG(1)); /* empty lists don't exist */
}

static void cmd_lpop(server_t *s, client_t *c) { pop_generic(s, c, 1); }
static void cmd_rpop(server_t *s, client_t *c) { pop_generic(s, c, 0); }

static void cmd_llen(server_t *s, client_t *c) {
    int bad;
    obj_t *o = lookup_list(s, c, ARG(1), &bad);
    if (!bad) resp_int(OUT, o ? (long long)list_len(o->v.list) : 0);
}

static void cmd_lindex(server_t *s, client_t *c) {
    long long idx;
    if (!parse_ll(c, ARG(2), &idx)) return;
    int bad;
    obj_t *o = lookup_list(s, c, ARG(1), &bad);
    if (bad) return;
    if (!o) {
        resp_null(OUT);
        return;
    }
    long long len = (long long)list_len(o->v.list);
    if (idx < 0) idx += len;
    const litem_t *item = idx >= 0 ? list_at(o->v.list, (size_t)idx) : NULL;
    if (item)
        resp_bulk(OUT, item->ptr, item->len);
    else
        resp_null(OUT);
}

static void cmd_lrange(server_t *s, client_t *c) {
    long long start, stop;
    if (!parse_ll(c, ARG(2), &start) || !parse_ll(c, ARG(3), &stop)) return;
    int bad;
    obj_t *o = lookup_list(s, c, ARG(1), &bad);
    if (bad) return;
    if (!o) {
        resp_array(OUT, 0);
        return;
    }
    long long len = (long long)list_len(o->v.list);
    if (start < 0) start += len;
    if (stop < 0) stop += len;
    if (start < 0) start = 0;
    if (start > stop || start >= len) {
        resp_array(OUT, 0);
        return;
    }
    if (stop >= len) stop = len - 1;
    resp_array(OUT, (size_t)(stop - start + 1));
    for (long long i = start; i <= stop; i++) {
        const litem_t *item = list_at(o->v.list, (size_t)i);
        resp_bulk(OUT, item->ptr, item->len);
    }
}

/* -------------------------------------------------------------------- table */

static const command_t command_table[] = {
    {"ping", -1, 0, cmd_ping},
    {"echo", 2, 0, cmd_echo},
    {"quit", -1, 0, cmd_quit},
    {"select", 2, 0, cmd_select},
    {"shutdown", -1, 0, cmd_shutdown},
    {"command", -1, 0, cmd_command},
    {"config", -2, 0, cmd_config},
    {"info", -1, 0, cmd_info},
    {"dbsize", 1, 0, cmd_dbsize},
    {"flushall", -1, CMD_WRITE, cmd_flushall},
    {"flushdb", -1, CMD_WRITE, cmd_flushall},
    {"bgrewriteaof", 1, 0, cmd_bgrewriteaof},
    {"keys", 2, 0, cmd_keys},
    {"exists", -2, 0, cmd_exists},
    {"del", -2, CMD_WRITE, cmd_del},
    {"unlink", -2, CMD_WRITE, cmd_del},
    {"type", 2, 0, cmd_type},
    {"rename", 3, CMD_WRITE, cmd_rename},
    {"set", -3, CMD_WRITE, cmd_set},
    {"get", 2, 0, cmd_get},
    {"mget", -2, 0, cmd_mget},
    {"mset", -3, CMD_WRITE, cmd_mset},
    {"incr", 2, CMD_WRITE, cmd_incr},
    {"decr", 2, CMD_WRITE, cmd_decr},
    {"incrby", 3, CMD_WRITE, cmd_incrby},
    {"decrby", 3, CMD_WRITE, cmd_decrby},
    {"append", 3, CMD_WRITE, cmd_append},
    {"strlen", 2, 0, cmd_strlen},
    {"expire", 3, CMD_WRITE, cmd_expire},
    {"pexpire", 3, CMD_WRITE, cmd_pexpire},
    {"expireat", 3, CMD_WRITE, cmd_expireat},
    {"pexpireat", 3, CMD_WRITE, cmd_pexpireat},
    {"ttl", 2, 0, cmd_ttl},
    {"pttl", 2, 0, cmd_pttl},
    {"persist", 2, CMD_WRITE, cmd_persist},
    {"lpush", -3, CMD_WRITE, cmd_lpush},
    {"rpush", -3, CMD_WRITE, cmd_rpush},
    {"lpop", -2, CMD_WRITE, cmd_lpop},
    {"rpop", -2, CMD_WRITE, cmd_rpop},
    {"llen", 2, 0, cmd_llen},
    {"lindex", 3, 0, cmd_lindex},
    {"lrange", 4, 0, cmd_lrange},
};

void commands_register(server_t *s) {
    s->commands = dict_create(NULL);
    for (size_t i = 0; i < sizeof(command_table) / sizeof(command_table[0]); i++) {
        const command_t *cmd = &command_table[i];
        dict_add(s->commands, cmd->name, strlen(cmd->name), (void *)cmd);
    }
}

void commands_free(server_t *s) {
    dict_release(s->commands);
    s->commands = NULL;
}
