/* aof.h - append-only file persistence.
 *
 * Every write command is appended to the file as RESP. On startup the file is
 * replayed to rebuild the dataset. BGREWRITEAOF fork()s a child that writes a
 * compact snapshot of the dataset while the parent keeps serving clients and
 * buffers new writes; the parent then appends that buffer and atomically
 * renames the new file into place. */
#ifndef KIVI_AOF_H
#define KIVI_AOF_H

#include <stdint.h>
#include <sys/types.h>

#include "buf.h"
#include "util.h"

typedef enum { AOF_FSYNC_NO = 0, AOF_FSYNC_EVERYSEC = 1, AOF_FSYNC_ALWAYS = 2 } aof_fsync_t;

typedef struct {
    int enabled;
    char *filename;
    aof_fsync_t fsync_policy;
    int fd;
    buf_t buf;             /* writes not yet written to fd */
    int64_t last_fsync_ms; /* for everysec */
    int unsynced;          /* bytes written since last fsync */
    int write_error;       /* last write failed; refuse writes until it succeeds */
    pid_t child_pid;       /* rewrite child, or -1 */
    char *rewrite_tmpfile;
    buf_t rewrite_buf; /* writes that happened while the child ran */
    int64_t rewrite_start_ms;
    int last_rewrite_ok;
    uint64_t rewrites;
    long long current_size;
    long long base_size; /* size right after the last rewrite / load */
    int loading;
} aof_t;

struct server;

void aof_init(aof_t *a);

/* Replay the file into the dataset, then open it for appending. Returns 0 on
 * success. A truncated final command is tolerated and trimmed off. */
int aof_load_and_open(struct server *s);

void aof_feed(aof_t *a, size_t argc, const slice_t *argv);

/* Write buffered data to the file (and fsync for "always"). Called before the
 * event loop sleeps, so replies are only sent after their writes hit the AOF. */
void aof_flush(aof_t *a);

/* Periodic work: everysec fsync and reaping the rewrite child. */
void aof_cron(struct server *s);

/* Start a background rewrite. Returns 0 on success, -1 with errno-ish message. */
int aof_rewrite_start(struct server *s, const char **err);

void aof_shutdown(aof_t *a);

const char *aof_fsync_name(aof_fsync_t p);

/* Write a compact representation of the dataset to fd (used by the child). */
int aof_write_snapshot(struct server *s, int fd);

#endif
