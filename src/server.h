/* server.h - server state, clients and the event loop. */
#ifndef KIVI_SERVER_H
#define KIVI_SERVER_H

#include <signal.h>
#include <stdint.h>
#include <sys/types.h>

#include "aof.h"
#include "buf.h"
#include "db.h"
#include "dict.h"
#include "resp.h"

#define KIVI_VERSION "0.1.0"

#define CLIENT_CLOSE_AFTER_REPLY (1 << 0) /* flush replies, then close */
#define CLIENT_CLOSE_ASAP (1 << 1)        /* close without flushing */
#define CLIENT_WANT_WRITE (1 << 2)        /* EPOLLOUT is registered */
#define CLIENT_FAKE (1 << 3)              /* no socket: used to replay the AOF */

#define MAX_QUERY_BUF (1024u * 1024 * 1024)
#define MAX_REPLY_BUF (512u * 1024 * 1024)

typedef enum { LOG_DEBUG = 0, LOG_INFO = 1, LOG_WARN = 2 } loglevel_t;

typedef struct client {
    int fd;
    uint64_t id;
    int flags;
    buf_t query;
    buf_t reply;
    resp_cmd_t cmd;
    int64_t last_interaction_ms;
    long clients_idx; /* position in server.clients */
    long pending_idx; /* position in server.pending, or -1 */
    char addr[64];
} client_t;

typedef struct server {
    /* config */
    char *bind;
    int port;
    int maxclients;
    int timeout_sec; /* close idle clients after this many seconds; 0 = never */
    int hz;          /* cron frequency */
    loglevel_t loglevel;

    /* runtime */
    int epfd;
    int listen_fd;
    volatile sig_atomic_t shutdown_requested;
    db_t db;
    dict_t *commands;
    int64_t cmd_time_ms; /* time snapshot for the command being executed */

    client_t **clients;
    size_t nclients, clients_cap;
    client_t **pending; /* clients with replies waiting to be written */
    size_t npending, pending_cap;
    uint64_t next_client_id;

    aof_t aof;

    /* stats */
    int64_t start_ms;
    uint64_t stat_commands;
    uint64_t stat_connections;
    uint64_t stat_rejected;
} server_t;

typedef void (*command_proc_t)(server_t *s, client_t *c);

typedef struct {
    const char *name;
    int arity; /* exact argc, or -N for "at least N" */
    int flags;
    command_proc_t proc;
} command_t;

#define CMD_WRITE (1 << 0)

/* Logging. */
void log_msg(loglevel_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log_set_level(loglevel_t level);

/* Server lifecycle. */
void server_init_config(server_t *s);
int server_start(server_t *s);
void server_run(server_t *s);
void server_shutdown(server_t *s);

/* Execute the command currently parsed into c->cmd. */
void server_exec(server_t *s, client_t *c);

/* Create a client with no socket (used for AOF replay). */
client_t *client_create_fake(void);
void client_free_fake(client_t *c);

/* Append a write to the AOF (no-op when the AOF is off or loading). */
void propagate(server_t *s, size_t argc, const slice_t *argv);

/* commands.c */
void commands_register(server_t *s);
void commands_free(server_t *s);

#endif
