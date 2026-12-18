/* kivi_wasm.c - the glue that runs kivi's core in a browser.
 *
 * The browser build compiles kivi's own resp.c, commands.c, db.c, dict.c,
 * siphash.c, list.c, object.c, buf.c, mem.c and util.c to WebAssembly,
 * unchanged. Only the parts that need an operating system are replaced here:
 *
 *   server.c  (sockets, epoll, the event loop)  -> kivi_exec(), called by JS
 *                                                  for each line typed
 *   aof.c     (files, fsync, fork)              -> an in-memory append-only log;
 *                                                  BGREWRITEAOF runs at once,
 *                                                  since a browser has no fork()
 *   main.c    (options, signals)                -> kivi_init()
 *
 * The cron (active expiry, incremental rehashing) is driven by a JS timer at
 * the server's default 10 Hz. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../src/aof.h"
#include "../src/list.h"
#include "../src/mem.h"
#include "../src/server.h"

#define EXPORT(name) __attribute__((export_name(#name)))
#define ACTIVE_EXPIRE_BUDGET_US 1000
#define REWRITE_ITEMS_PER_CMD 64 /* same as aof.c */

static server_t server;
static client_t *web_client;
static buf_t aof_log; /* the "file": everything written to the AOF so far */
static buf_t io;      /* scratch buffer shared with JS for input and output */

/* ------------------------------------------------------------ server.c parts */

void log_set_level(loglevel_t level) { (void)level; }

void log_msg(loglevel_t level, const char *fmt, ...) {
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap); /* shows up in the browser console */
    va_end(ap);
    fputc('\n', stderr);
}

client_t *client_create_fake(void) {
    client_t *c = xcalloc(1, sizeof(*c));
    c->fd = -1;
    c->pending_idx = c->clients_idx = -1;
    c->flags = CLIENT_FAKE;
    buf_init(&c->query);
    buf_init(&c->reply);
    snprintf(c->addr, sizeof(c->addr), "browser");
    return c;
}

void client_free_fake(client_t *c) {
    buf_free(&c->query);
    buf_free(&c->reply);
    resp_cmd_free(&c->cmd);
    xfree(c);
}

void propagate(server_t *s, size_t argc, const slice_t *argv) { aof_feed(&s->aof, argc, argv); }

/* Same as server_exec() in server.c. */
void server_exec(server_t *s, client_t *c) {
    slice_t name = c->cmd.argv[0];
    char lower[32];
    const command_t *cmd = NULL;
    if (name.len < sizeof(lower)) {
        for (size_t i = 0; i < name.len; i++) {
            char ch = name.ptr[i];
            lower[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
        }
        cmd = dict_fetch(s->commands, lower, name.len);
    }
    if (!cmd) {
        resp_error(&c->reply, "ERR unknown command '%.*s'", (int)(name.len > 64 ? 64 : name.len),
                   name.ptr);
        return;
    }
    long argc = (long)c->cmd.argc;
    if ((cmd->arity > 0 && argc != cmd->arity) || (cmd->arity < 0 && argc < -cmd->arity)) {
        resp_error(&c->reply, "ERR wrong number of arguments for '%s' command", cmd->name);
        return;
    }
    s->cmd_time_ms = mstime();
    cmd->proc(s, c);
    s->stat_commands++;
}

/* --------------------------------------------------------------- aof.c parts */

const char *aof_fsync_name(aof_fsync_t p) {
    switch (p) {
    case AOF_FSYNC_ALWAYS: return "always";
    case AOF_FSYNC_EVERYSEC: return "everysec";
    default: return "no";
    }
}

void aof_init(aof_t *a) {
    memset(a, 0, sizeof(*a));
    a->fd = -1;
    a->child_pid = -1;
    a->last_rewrite_ok = 1;
    buf_init(&a->buf);
    buf_init(&a->rewrite_buf);
}

/* Writes go straight into the in-memory log: there is no file to flush to. */
void aof_feed(aof_t *a, size_t argc, const slice_t *argv) {
    if (!a->enabled || a->loading) return;
    size_t before = aof_log.len;
    resp_encode_command(&aof_log, argc, argv);
    a->current_size += (long long)(aof_log.len - before);
}

/* The same compact snapshot as aof_write_snapshot() in aof.c, into a buffer. */
static void snapshot(server_t *s, buf_t *out) {
    int64_t now = mstime();
    dict_iter_t it;
    dict_iter_init(&it, s->db.keys);
    dict_entry_t *e;
    while ((e = dict_next(&it))) {
        slice_t key = {e->key, e->klen};
        int64_t when = db_get_expire(&s->db, key);
        if (when >= 0 && when <= now) continue;
        obj_t *o = e->val;
        if (o->type == OBJ_STRING) {
            slice_t argv[3] = {SLICE_LIT("SET"), key, {o->v.str.ptr, o->v.str.len}};
            resp_encode_command(out, 3, argv);
        } else {
            list_t *l = o->v.list;
            for (size_t i = 0; i < list_len(l); i += REWRITE_ITEMS_PER_CMD) {
                size_t n = list_len(l) - i;
                if (n > REWRITE_ITEMS_PER_CMD) n = REWRITE_ITEMS_PER_CMD;
                resp_array(out, n + 2);
                resp_bulk(out, "RPUSH", 5);
                resp_bulk(out, key.ptr, key.len);
                for (size_t j = 0; j < n; j++) {
                    const litem_t *item = list_at(l, i + j);
                    resp_bulk(out, item->ptr, item->len);
                }
            }
        }
        if (when >= 0) {
            char num[32];
            size_t nl = ll2string(num, sizeof(num), when);
            slice_t argv[3] = {SLICE_LIT("PEXPIREAT"), key, {num, nl}};
            resp_encode_command(out, 3, argv);
        }
    }
    dict_iter_release(&it);
}

int aof_rewrite_start(server_t *s, const char **err) {
    aof_t *a = &s->aof;
    if (!a->enabled) {
        *err = "ERR the append only file is disabled (start with --appendonly yes)";
        return -1;
    }
    buf_t fresh;
    buf_init(&fresh);
    snapshot(s, &fresh);
    buf_free(&aof_log);
    aof_log = fresh;
    a->current_size = a->base_size = (long long)aof_log.len;
    a->rewrites++;
    a->last_rewrite_ok = 1;
    return 0;
}

/* Rebuild the dataset by replaying the log, like aof_load_and_open(). */
static int replay(server_t *s, const char *data, size_t len, size_t *ncmds) {
    s->aof.loading = 1;
    s->db.loading = 1;
    client_t *fake = client_create_fake();
    size_t pos = 0;
    int rc = 0;
    *ncmds = 0;
    while (pos < len) {
        size_t consumed = 0;
        const char *err = NULL;
        resp_status_t st = resp_parse(data + pos, len - pos, &fake->cmd, &consumed, &err);
        if (st == RESP_INCOMPLETE) break; /* a torn last write: keep what came before */
        if (st == RESP_ERR) {
            rc = -1;
            break;
        }
        if (fake->cmd.argc) {
            server_exec(s, fake);
            if (fake->reply.len && fake->reply.data[0] == '-') {
                rc = -1;
                break;
            }
            buf_clear(&fake->reply);
            (*ncmds)++;
        }
        pos += consumed;
    }
    client_free_fake(fake);
    s->aof.loading = 0;
    s->db.loading = 0;
    if (rc == 0) buf_append(&aof_log, data, pos);
    s->aof.current_size = s->aof.base_size = (long long)aof_log.len;
    return rc;
}

/* ------------------------------------------------------------------ exports */

static void start(void) {
    memset(&server, 0, sizeof(server));
    server.hz = 10;
    server.maxclients = 1;
    server.port = 6379;
    server.bind = xmemdup("browser", 7);
    aof_init(&server.aof);
    server.aof.enabled = 1;
    server.aof.fsync_policy = AOF_FSYNC_NO; /* nothing to fsync in memory */
    server.aof.filename = xmemdup("appendonly.aof", 14);
    server.start_ms = mstime();
    db_init(&server.db);
    commands_register(&server);
    buf_init(&aof_log);
    web_client = client_create_fake();
    web_client->flags = 0;
}

static void stop(void) {
    client_free_fake(web_client);
    commands_free(&server);
    db_free(&server.db);
    buf_free(&server.aof.buf);
    buf_free(&server.aof.rewrite_buf);
    xfree(server.aof.filename);
    xfree(server.bind);
    buf_free(&aof_log);
}

/* Start kivi. If `len` bytes of an earlier AOF are waiting in the io buffer,
 * replay them first. Returns the number of commands replayed, or -1 if the
 * log could not be replayed (kivi then starts empty). */
EXPORT(kivi_init) long kivi_init(size_t len) {
    uint8_t seed[16];
    if (getentropy(seed, sizeof(seed)) != 0) memset(seed, 7, sizeof(seed));
    dict_set_hash_seed(seed);
    buf_t old;
    buf_init(&old);
    if (len) buf_append(&old, io.data, len);
    start();
    long result = 0;
    if (len) {
        size_t n = 0;
        if (replay(&server, old.data, old.len, &n) != 0) {
            stop();
            start();
            result = -1;
        } else {
            result = (long)n;
        }
    }
    buf_free(&old);
    return result;
}

/* SHUTDOWN: like stopping the process and starting it again with the same
 * AOF. Returns what kivi_init() returns. */
EXPORT(kivi_restart) long kivi_restart(void) {
    buf_t saved = aof_log;
    buf_init(&aof_log);
    stop();
    aof_log = saved;
    buf_clear(&io);
    buf_append(&io, aof_log.data, aof_log.len);
    buf_free(&aof_log);
    return kivi_init(io.len);
}

/* A buffer of at least n bytes that JS can write a request into. */
EXPORT(kivi_io) char *kivi_io(size_t n) {
    io.len = io.pos = 0;
    buf_reserve(&io, n + 1);
    return io.data;
}

/* Feed `len` bytes from the io buffer to kivi as if they had arrived on the
 * socket, run every complete command, and leave the RESP reply in the io
 * buffer. Returns the reply length. Bit 0 of kivi_flags() says SHUTDOWN or
 * QUIT asked for the connection to close. */
EXPORT(kivi_exec) size_t kivi_exec(size_t len) {
    client_t *c = web_client;
    buf_append(&c->query, io.data, len);
    while (buf_rlen(&c->query) && !(c->flags & (CLIENT_CLOSE_AFTER_REPLY | CLIENT_CLOSE_ASAP))) {
        size_t consumed = 0;
        const char *err = NULL;
        resp_status_t st =
            resp_parse(buf_rptr(&c->query), buf_rlen(&c->query), &c->cmd, &consumed, &err);
        if (st == RESP_INCOMPLETE) break;
        if (st == RESP_ERR) {
            resp_error(&c->reply, "ERR %s", err);
            buf_clear(&c->query);
            break;
        }
        if (c->cmd.argc) server_exec(&server, c);
        buf_consume(&c->query, consumed);
    }
    buf_trim_idle(&c->query, 64 * 1024);
    io.len = io.pos = 0;
    buf_append(&io, buf_rptr(&c->reply), buf_rlen(&c->reply));
    buf_clear(&c->reply);
    return io.len;
}

EXPORT(kivi_flags) int kivi_flags(void) {
    int f = 0;
    if (web_client->flags & CLIENT_CLOSE_AFTER_REPLY) f |= 1;
    if (server.shutdown_requested) f |= 2;
    web_client->flags &= ~CLIENT_CLOSE_AFTER_REPLY;
    return f;
}

EXPORT(kivi_io_ptr) const char *kivi_io_ptr(void) { return io.data; }

/* The server's 10 Hz cron: active expiry and incremental rehashing. */
EXPORT(kivi_cron) void kivi_cron(void) {
    db_active_expire(&server.db, mstime(), ACTIVE_EXPIRE_BUDGET_US);
    db_cron(&server.db);
}

/* A copy of the AOF into the io buffer. Returns its length. */
EXPORT(kivi_aof) size_t kivi_aof(void) {
    io.len = io.pos = 0;
    buf_append(&io, aof_log.data, aof_log.len);
    return io.len;
}

/* Internals for the page's side panel, as JSON in the io buffer. */
EXPORT(kivi_stats) size_t kivi_stats(void) {
    dict_t *d = server.db.keys;
    io.len = io.pos = 0;
    buf_appendf(&io,
                "{\"keys\":%zu,\"expires\":%zu,\"expired\":%llu,\"t0\":%zu,\"t0used\":%zu,"
                "\"t1\":%zu,\"t1used\":%zu,\"rehashidx\":%ld,\"mem\":%zu,\"aof\":%zu,"
                "\"rewrites\":%llu,\"commands\":%llu}",
                db_size(&server.db), db_expires_size(&server.db),
                (unsigned long long)server.db.stat_expired, d->ht[0].size, d->ht[0].used,
                d->ht[1].size, d->ht[1].used, d->rehashidx, mem_used(), aof_log.len,
                (unsigned long long)server.aof.rewrites,
                (unsigned long long)server.stat_commands);
    return io.len;
}
