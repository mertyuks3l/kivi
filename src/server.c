/* server.c - networking and the event loop.
 *
 * A single thread runs an epoll loop over non-blocking sockets:
 *
 *   read -> parse every complete command in the buffer (pipelining) -> execute
 *        -> queue the client for writing
 *   before sleeping: flush the AOF, then write queued replies; only clients
 *        whose socket would block get EPOLLOUT registered.
 *
 * Writing replies after the AOF flush means a client never sees "OK" for a
 * write that is not yet in the file (with appendfsync always, not yet on disk).
 * A periodic cron handles active expiry, incremental rehashing, AOF fsync and
 * the rewrite child, and idle-client timeouts. */
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "mem.h"

#define MAX_EVENTS 1024
#define READ_CHUNK (16 * 1024)
#define MAX_WRITE_PER_EVENT (1024 * 1024)
#define MAX_ACCEPTS_PER_EVENT 1000
#define ACTIVE_EXPIRE_BUDGET_US 1000

static loglevel_t current_loglevel = LOG_INFO;

void log_set_level(loglevel_t level) { current_loglevel = level; }

void log_msg(loglevel_t level, const char *fmt, ...) {
    if (level < current_loglevel) return;
    char ts[64];
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct tm tm;
    localtime_r(&now.tv_sec, &tm);
    size_t off = strftime(ts, sizeof(ts), "%d %b %Y %H:%M:%S", &tm);
    snprintf(ts + off, sizeof(ts) - off, ".%03ld", now.tv_nsec / 1000000);
    const char marks[] = {'.', '*', '#'};
    fprintf(stderr, "%d:M %s %c ", (int)getpid(), ts, marks[level]);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ------------------------------------------------------------------ clients */

static client_t *client_alloc(int fd) {
    client_t *c = xcalloc(1, sizeof(*c));
    c->fd = fd;
    c->pending_idx = -1;
    c->clients_idx = -1;
    buf_init(&c->query);
    buf_init(&c->reply);
    return c;
}

static void client_release(client_t *c) {
    buf_free(&c->query);
    buf_free(&c->reply);
    resp_cmd_free(&c->cmd);
    xfree(c);
}

client_t *client_create_fake(void) {
    client_t *c = client_alloc(-1);
    c->flags = CLIENT_FAKE;
    snprintf(c->addr, sizeof(c->addr), "aof-loader");
    return c;
}

void client_free_fake(client_t *c) { client_release(c); }

static void pending_remove(server_t *s, client_t *c) {
    if (c->pending_idx < 0) return;
    size_t i = (size_t)c->pending_idx;
    s->pending[i] = s->pending[--s->npending];
    s->pending[i]->pending_idx = (long)i;
    c->pending_idx = -1;
}

static void pending_add(server_t *s, client_t *c) {
    if (c->pending_idx >= 0 || (c->flags & CLIENT_FAKE)) return;
    if (s->npending == s->pending_cap) {
        s->pending_cap = s->pending_cap ? s->pending_cap * 2 : 64;
        s->pending = xrealloc(s->pending, s->pending_cap * sizeof(*s->pending));
    }
    c->pending_idx = (long)s->npending;
    s->pending[s->npending++] = c;
}

static void free_client(server_t *s, client_t *c) {
    log_msg(LOG_DEBUG, "Client closed: %s", c->addr);
    epoll_ctl(s->epfd, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    pending_remove(s, c);
    if (c->clients_idx >= 0) {
        size_t i = (size_t)c->clients_idx;
        s->clients[i] = s->clients[--s->nclients];
        s->clients[i]->clients_idx = (long)i;
    }
    client_release(c);
}

static int set_events(server_t *s, client_t *c, int want_write) {
    struct epoll_event ev = {.events = EPOLLIN | (want_write ? EPOLLOUT : 0u), .data.ptr = c};
    if (epoll_ctl(s->epfd, EPOLL_CTL_MOD, c->fd, &ev) != 0) return -1;
    if (want_write)
        c->flags |= CLIENT_WANT_WRITE;
    else
        c->flags &= ~CLIENT_WANT_WRITE;
    return 0;
}

/* Write as much of the reply buffer as the socket takes. Returns -1 if the
 * client was freed. */
static int write_to_client(server_t *s, client_t *c) {
    size_t written = 0;
    while (buf_rlen(&c->reply) && written < MAX_WRITE_PER_EVENT) {
        ssize_t n = send(c->fd, buf_rptr(&c->reply), buf_rlen(&c->reply), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            log_msg(LOG_DEBUG, "Error writing to client %s: %s", c->addr, strerror(errno));
            free_client(s, c);
            return -1;
        }
        buf_consume(&c->reply, (size_t)n);
        written += (size_t)n;
    }
    if (buf_rlen(&c->reply) == 0) {
        buf_trim_idle(&c->reply, 64 * 1024);
        if (c->flags & CLIENT_CLOSE_AFTER_REPLY) {
            free_client(s, c);
            return -1;
        }
        if ((c->flags & CLIENT_WANT_WRITE) && set_events(s, c, 0) != 0) {
            free_client(s, c);
            return -1;
        }
    } else if (!(c->flags & CLIENT_WANT_WRITE) && set_events(s, c, 1) != 0) {
        free_client(s, c);
        return -1;
    }
    return 0;
}

void propagate(server_t *s, size_t argc, const slice_t *argv) { aof_feed(&s->aof, argc, argv); }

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
    if ((cmd->flags & CMD_WRITE) && s->aof.write_error) {
        resp_error(&c->reply, "MISCONF Errors writing to the AOF file, writes are refused");
        return;
    }
    s->cmd_time_ms = mstime();
    cmd->proc(s, c);
    s->stat_commands++;
}

/* Execute every complete command in the query buffer. */
static void process_input(server_t *s, client_t *c) {
    while (buf_rlen(&c->query) && !(c->flags & (CLIENT_CLOSE_AFTER_REPLY | CLIENT_CLOSE_ASAP))) {
        size_t consumed = 0;
        const char *err = NULL;
        resp_status_t st =
            resp_parse(buf_rptr(&c->query), buf_rlen(&c->query), &c->cmd, &consumed, &err);
        if (st == RESP_INCOMPLETE) break;
        if (st == RESP_ERR) {
            resp_error(&c->reply, "ERR %s", err);
            c->flags |= CLIENT_CLOSE_AFTER_REPLY;
            buf_clear(&c->query);
            break;
        }
        if (c->cmd.argc) server_exec(s, c);
        buf_consume(&c->query, consumed);
        if (buf_rlen(&c->reply) > MAX_REPLY_BUF) {
            log_msg(LOG_WARN, "Closing client %s: output buffer over limit", c->addr);
            c->flags |= CLIENT_CLOSE_ASAP;
        }
    }
    buf_trim_idle(&c->query, 64 * 1024);
}

/* Returns -1 if the client was freed. */
static int read_from_client(server_t *s, client_t *c) {
    buf_reserve(&c->query, READ_CHUNK);
    ssize_t n = read(c->fd, c->query.data + c->query.len, c->query.cap - c->query.len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        log_msg(LOG_DEBUG, "Error reading from client %s: %s", c->addr, strerror(errno));
        free_client(s, c);
        return -1;
    }
    if (n == 0) {
        free_client(s, c);
        return -1;
    }
    c->query.len += (size_t)n;
    c->last_interaction_ms = mstime();
    if (buf_rlen(&c->query) > MAX_QUERY_BUF) {
        log_msg(LOG_WARN, "Closing client %s: query buffer over limit", c->addr);
        free_client(s, c);
        return -1;
    }
    if (!(c->flags & CLIENT_CLOSE_AFTER_REPLY)) process_input(s, c);
    if (c->flags & CLIENT_CLOSE_ASAP) {
        free_client(s, c);
        return -1;
    }
    if (buf_rlen(&c->reply)) pending_add(s, c);
    return 0;
}

static void accept_clients(server_t *s) {
    for (int i = 0; i < MAX_ACCEPTS_PER_EVENT; i++) {
        struct sockaddr_storage sa;
        socklen_t salen = sizeof(sa);
        int fd =
            accept4(s->listen_fd, (struct sockaddr *)&sa, &salen, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                log_msg(LOG_WARN, "accept: %s", strerror(errno));
            return;
        }
        s->stat_connections++;
        if ((int)s->nclients >= s->maxclients) {
            static const char msg[] = "-ERR max number of clients reached\r\n";
            ssize_t ignored = send(fd, msg, sizeof(msg) - 1, MSG_NOSIGNAL);
            (void)ignored;
            close(fd);
            s->stat_rejected++;
            continue;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        client_t *c = client_alloc(fd);
        c->id = ++s->next_client_id;
        c->last_interaction_ms = mstime();
        char host[NI_MAXHOST], serv[NI_MAXSERV];
        if (getnameinfo((struct sockaddr *)&sa, salen, host, sizeof(host), serv, sizeof(serv),
                        NI_NUMERICHOST | NI_NUMERICSERV) == 0)
            snprintf(c->addr, sizeof(c->addr), "%.46s:%.8s", host, serv);
        else
            snprintf(c->addr, sizeof(c->addr), "fd=%d", fd);

        struct epoll_event ev = {.events = EPOLLIN, .data.ptr = c};
        if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            log_msg(LOG_WARN, "epoll_ctl: %s", strerror(errno));
            close(fd);
            client_release(c);
            continue;
        }
        if (s->nclients == s->clients_cap) {
            s->clients_cap = s->clients_cap ? s->clients_cap * 2 : 64;
            s->clients = xrealloc(s->clients, s->clients_cap * sizeof(*s->clients));
        }
        c->clients_idx = (long)s->nclients;
        s->clients[s->nclients++] = c;
        log_msg(LOG_DEBUG, "Accepted %s", c->addr);
    }
}

/* -------------------------------------------------------------------- server */

void server_init_config(server_t *s) {
    memset(s, 0, sizeof(*s));
    s->bind = xmemdup("127.0.0.1", 9);
    s->port = 6379;
    s->maxclients = 10000;
    s->timeout_sec = 0;
    s->hz = 10;
    s->loglevel = LOG_INFO;
    s->epfd = s->listen_fd = -1;
    aof_init(&s->aof);
    s->aof.filename = xmemdup("appendonly.aof", 14);
}

static int listen_on(server_t *s) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST;
    char port[16];
    snprintf(port, sizeof(port), "%d", s->port);
    int rc = getaddrinfo(s->bind, port, &hints, &res);
    if (rc != 0) {
        log_msg(LOG_WARN, "Invalid bind address %s: %s", s->bind, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            log_msg(LOG_WARN, "Could not create socket for %s: %s", s->bind, strerror(errno));
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 511) == 0) break;
        log_msg(LOG_WARN, "Could not listen on %s:%d: %s", s->bind, s->port, strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;
    if (s->port == 0) { /* report the port the kernel picked */
        struct sockaddr_storage sa;
        socklen_t len = sizeof(sa);
        if (getsockname(fd, (struct sockaddr *)&sa, &len) == 0)
            s->port = ntohs(sa.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&sa)->sin6_port
                                                     : ((struct sockaddr_in *)&sa)->sin_port);
    }
    s->listen_fd = fd;
    return 0;
}

int server_start(server_t *s) {
    log_set_level(s->loglevel);
    s->start_ms = mstime();
    db_init(&s->db);
    commands_register(s);
    if (s->aof.enabled && aof_load_and_open(s) != 0) return -1;
    if (listen_on(s) != 0) return -1;
    s->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (s->epfd < 0) {
        log_msg(LOG_WARN, "epoll_create1: %s", strerror(errno));
        return -1;
    }
    struct epoll_event ev = {.events = EPOLLIN, .data.ptr = &s->listen_fd};
    if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, s->listen_fd, &ev) != 0) return -1;
    log_msg(LOG_INFO, "kivi %s ready to accept connections on %s:%d (aof %s)", KIVI_VERSION,
            s->bind, s->port, s->aof.enabled ? aof_fsync_name(s->aof.fsync_policy) : "off");
    return 0;
}

static void before_sleep(server_t *s) {
    aof_flush(&s->aof);
    while (s->npending) {
        client_t *c = s->pending[s->npending - 1];
        pending_remove(s, c);
        write_to_client(s, c);
    }
}

static void server_cron(server_t *s) {
    int64_t now = mstime();
    db_active_expire(&s->db, now, ACTIVE_EXPIRE_BUDGET_US);
    if (s->aof.child_pid == -1) db_cron(&s->db);
    aof_cron(s);
    if (s->timeout_sec > 0) {
        for (size_t i = s->nclients; i-- > 0;) {
            client_t *c = s->clients[i];
            if (now - c->last_interaction_ms > (int64_t)s->timeout_sec * 1000) {
                log_msg(LOG_DEBUG, "Closing idle client %s", c->addr);
                free_client(s, c);
            }
        }
    }
}

void server_run(server_t *s) {
    struct epoll_event events[MAX_EVENTS];
    int64_t period = 1000 / (s->hz > 0 ? s->hz : 10);
    int64_t next_cron = mstime() + period;
    while (!s->shutdown_requested) {
        before_sleep(s);
        int64_t wait = next_cron - mstime();
        if (wait < 0) wait = 0;
        int n = epoll_wait(s->epfd, events, MAX_EVENTS, (int)wait);
        if (n < 0 && errno != EINTR) {
            log_msg(LOG_WARN, "epoll_wait: %s", strerror(errno));
            break;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].data.ptr == &s->listen_fd) {
                accept_clients(s);
                continue;
            }
            client_t *c = events[i].data.ptr;
            uint32_t ev = events[i].events;
            if ((ev & (EPOLLIN | EPOLLERR | EPOLLHUP)) && read_from_client(s, c) < 0) continue;
            if ((ev & EPOLLOUT) && c->pending_idx < 0) write_to_client(s, c);
        }
        if (mstime() >= next_cron) {
            server_cron(s);
            next_cron = mstime() + period;
        }
    }
    before_sleep(s); /* deliver replies queued before the shutdown request */
}

void server_shutdown(server_t *s) {
    log_msg(LOG_INFO, "Shutting down");
    aof_shutdown(&s->aof);
    while (s->nclients) free_client(s, s->clients[s->nclients - 1]);
    if (s->listen_fd >= 0) close(s->listen_fd);
    if (s->epfd >= 0) close(s->epfd);
    xfree(s->clients);
    xfree(s->pending);
    commands_free(s);
    db_free(&s->db);
    xfree(s->bind);
    xfree(s->aof.filename);
    log_msg(LOG_INFO, "Bye");
}
