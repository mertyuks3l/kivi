/* aof.c - append-only file persistence. */
#include "aof.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"
#include "server.h"

#define SNAPSHOT_FLUSH_BYTES (64 * 1024)
#define REWRITE_ITEMS_PER_CMD 64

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
    a->fsync_policy = AOF_FSYNC_EVERYSEC;
    a->last_rewrite_ok = 1;
    buf_init(&a->buf);
    buf_init(&a->rewrite_buf);
}

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static long long file_size(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? (long long)st.st_size : 0;
}

static int read_file(const char *path, buf_t *out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    for (;;) {
        buf_reserve(out, 64 * 1024);
        ssize_t n = read(fd, out->data + out->len, out->cap - out->len);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        if (n == 0) break;
        out->len += (size_t)n;
    }
    close(fd);
    return 0;
}

int aof_load_and_open(server_t *s) {
    aof_t *a = &s->aof;
    buf_t file;
    buf_init(&file);
    if (read_file(a->filename, &file) == 0) {
        int64_t start = ustime();
        a->loading = 1;
        s->db.loading = 1;
        client_t *fake = client_create_fake();
        size_t pos = 0, len = file.len;
        long long ncmds = 0;
        int rc = 0;
        while (pos < len) {
            size_t consumed = 0;
            const char *err = NULL;
            resp_status_t st = resp_parse(file.data + pos, len - pos, &fake->cmd, &consumed, &err);
            if (st == RESP_INCOMPLETE) {
                /* Typically a crash in the middle of a write: keep everything
                 * before the partial command and cut the tail off. */
                log_msg(LOG_WARN, "AOF is truncated at offset %zu: discarding the last %zu bytes",
                        pos, len - pos);
                if (truncate(a->filename, (off_t)pos) != 0)
                    log_msg(LOG_WARN, "Could not truncate AOF: %s", strerror(errno));
                break;
            }
            if (st == RESP_ERR) {
                log_msg(LOG_WARN, "Bad AOF format at offset %zu: %s", pos, err);
                rc = -1;
                break;
            }
            if (fake->cmd.argc) {
                s->cmd_time_ms = mstime();
                server_exec(s, fake);
                if (fake->reply.len && fake->reply.data[0] == '-') {
                    log_msg(LOG_WARN, "AOF replay failed at offset %zu: %.*s", pos,
                            (int)fake->reply.len - 2, fake->reply.data + 1);
                    rc = -1;
                    break;
                }
                buf_clear(&fake->reply);
                ncmds++;
            }
            pos += consumed;
        }
        client_free_fake(fake);
        buf_free(&file);
        a->loading = 0;
        s->db.loading = 0;
        if (rc != 0) return -1;
        log_msg(LOG_INFO,
                "DB loaded from append only file: %lld commands, %zu keys in %.3f seconds", ncmds,
                db_size(&s->db), (double)(ustime() - start) / 1e6);
    } else {
        buf_free(&file);
        if (errno != ENOENT) {
            log_msg(LOG_WARN, "Can't open the append only file %s: %s", a->filename,
                    strerror(errno));
            return -1;
        }
    }
    a->fd = open(a->filename, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (a->fd < 0) {
        log_msg(LOG_WARN, "Can't open the append only file %s for writing: %s", a->filename,
                strerror(errno));
        return -1;
    }
    a->current_size = a->base_size = file_size(a->fd);
    a->last_fsync_ms = mstime();
    return 0;
}

void aof_feed(aof_t *a, size_t argc, const slice_t *argv) {
    if (!a->enabled || a->loading) return;
    resp_encode_command(&a->buf, argc, argv);
    if (a->child_pid != -1) resp_encode_command(&a->rewrite_buf, argc, argv);
}

void aof_flush(aof_t *a) {
    if (!a->enabled || a->fd < 0 || buf_rlen(&a->buf) == 0) return;
    while (buf_rlen(&a->buf)) {
        ssize_t n = write(a->fd, buf_rptr(&a->buf), buf_rlen(&a->buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (!a->write_error)
                log_msg(LOG_WARN, "Error writing to the AOF: %s (refusing writes until fixed)",
                        strerror(errno));
            a->write_error = 1;
            return;
        }
        buf_consume(&a->buf, (size_t)n);
        a->current_size += n;
        a->unsynced = 1;
    }
    if (a->write_error) {
        log_msg(LOG_INFO, "AOF write error resolved");
        a->write_error = 0;
    }
    if (a->fsync_policy == AOF_FSYNC_ALWAYS) {
        if (fdatasync(a->fd) != 0) {
            log_msg(LOG_WARN, "fdatasync on AOF failed: %s", strerror(errno));
            a->write_error = 1;
            return;
        }
        a->unsynced = 0;
        a->last_fsync_ms = mstime();
    }
    buf_trim_idle(&a->buf, 1024 * 1024);
}

/* Write a compact snapshot of the dataset: one SET per string, RPUSH batches
 * per list, and PEXPIREAT for keys with a TTL. Expired keys are skipped. */
int aof_write_snapshot(server_t *s, int fd) {
    buf_t out;
    buf_init(&out);
    int64_t now = mstime();
    int rc = 0;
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
            resp_encode_command(&out, 3, argv);
        } else {
            list_t *l = o->v.list;
            for (size_t i = 0; i < list_len(l); i += REWRITE_ITEMS_PER_CMD) {
                size_t n = list_len(l) - i;
                if (n > REWRITE_ITEMS_PER_CMD) n = REWRITE_ITEMS_PER_CMD;
                resp_array(&out, n + 2);
                resp_bulk(&out, "RPUSH", 5);
                resp_bulk(&out, key.ptr, key.len);
                for (size_t j = 0; j < n; j++) {
                    const litem_t *item = list_at(l, i + j);
                    resp_bulk(&out, item->ptr, item->len);
                }
            }
        }
        if (when >= 0) {
            char num[32];
            size_t nl = ll2string(num, sizeof(num), when);
            slice_t argv[3] = {SLICE_LIT("PEXPIREAT"), key, {num, nl}};
            resp_encode_command(&out, 3, argv);
        }
        if (out.len >= SNAPSHOT_FLUSH_BYTES) {
            if (write_all(fd, out.data, out.len) != 0) {
                rc = -1;
                break;
            }
            buf_clear(&out);
        }
    }
    dict_iter_release(&it);
    if (rc == 0 && out.len && write_all(fd, out.data, out.len) != 0) rc = -1;
    buf_free(&out);
    return rc;
}

int aof_rewrite_start(server_t *s, const char **err) {
    aof_t *a = &s->aof;
    if (!a->enabled) {
        *err = "ERR the append only file is disabled (start with --appendonly yes)";
        return -1;
    }
    if (a->child_pid != -1) {
        *err = "ERR Background append only file rewriting already in progress";
        return -1;
    }
    /* Make sure everything up to the fork is either in the old file or in the
     * snapshot; after the fork, new writes go to both the old file and
     * rewrite_buf. */
    aof_flush(a);

    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s.rewrite-%d.tmp", a->filename, (int)getpid());
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: write the snapshot and exit. The parent's memory is shared
         * copy-on-write, so this sees a consistent point-in-time dataset. */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        int ok = fd >= 0 && aof_write_snapshot(s, fd) == 0 && fsync(fd) == 0;
        if (fd >= 0) close(fd);
        _exit(ok ? 0 : 1);
    }
    if (pid < 0) {
        *err = "ERR can't fork() for the AOF rewrite";
        log_msg(LOG_WARN, "fork() failed: %s", strerror(errno));
        return -1;
    }
    a->child_pid = pid;
    a->rewrite_tmpfile = xmemdup(tmp, strlen(tmp));
    buf_clear(&a->rewrite_buf);
    a->rewrite_start_ms = mstime();
    dict_set_resize_enabled(0); /* limit copy-on-write while the child runs */
    log_msg(LOG_INFO, "Background AOF rewrite started by pid %d", (int)pid);
    return 0;
}

static void fsync_dir_of(const char *path) {
    char copy[4096];
    snprintf(copy, sizeof(copy), "%s", path);
    int dfd = open(dirname(copy), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
}

static void rewrite_done(server_t *s, int child_ok) {
    aof_t *a = &s->aof;
    int ok = child_ok;
    int fd = -1;
    if (ok) {
        /* Append the writes that happened while the child was running. */
        fd = open(a->rewrite_tmpfile, O_WRONLY | O_APPEND | O_CLOEXEC);
        ok = fd >= 0 && write_all(fd, a->rewrite_buf.data, a->rewrite_buf.len) == 0 &&
             fdatasync(fd) == 0 && rename(a->rewrite_tmpfile, a->filename) == 0;
    }
    if (ok) {
        fsync_dir_of(a->filename);
        /* fd now refers to the live file (rename keeps the inode). Anything
         * still in a->buf is already in rewrite_buf or the snapshot. */
        close(a->fd);
        a->fd = fd;
        buf_clear(&a->buf);
        a->current_size = a->base_size = file_size(fd);
        a->unsynced = 0;
        a->rewrites++;
        log_msg(LOG_INFO, "Background AOF rewrite finished in %lld ms, new size %lld bytes",
                (long long)(mstime() - a->rewrite_start_ms), a->current_size);
    } else {
        if (fd >= 0) close(fd);
        unlink(a->rewrite_tmpfile);
        log_msg(LOG_WARN, "Background AOF rewrite failed");
    }
    a->last_rewrite_ok = ok;
    a->child_pid = -1;
    xfree(a->rewrite_tmpfile);
    a->rewrite_tmpfile = NULL;
    buf_free(&a->rewrite_buf);
    dict_set_resize_enabled(1);
}

void aof_cron(server_t *s) {
    aof_t *a = &s->aof;
    if (!a->enabled) return;
    int64_t now = mstime();
    if (a->fsync_policy == AOF_FSYNC_EVERYSEC && a->unsynced && now - a->last_fsync_ms >= 1000) {
        if (fdatasync(a->fd) == 0) a->unsynced = 0;
        a->last_fsync_ms = now;
    }
    if (a->child_pid != -1) {
        int status;
        pid_t r = waitpid(a->child_pid, &status, WNOHANG);
        if (r == a->child_pid) rewrite_done(s, WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

void aof_shutdown(aof_t *a) {
    if (a->child_pid != -1) {
        kill(a->child_pid, SIGKILL);
        waitpid(a->child_pid, NULL, 0);
        unlink(a->rewrite_tmpfile);
        a->child_pid = -1;
    }
    if (a->fd >= 0) {
        aof_flush(a);
        fdatasync(a->fd);
        close(a->fd);
        a->fd = -1;
    }
    xfree(a->rewrite_tmpfile);
    a->rewrite_tmpfile = NULL;
    buf_free(&a->buf);
    buf_free(&a->rewrite_buf);
}
