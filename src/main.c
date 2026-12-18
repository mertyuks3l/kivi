/* main.c - command line parsing and process setup. */
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

#include "mem.h"
#include "server.h"

static server_t server;

static void on_signal(int sig) {
    (void)sig;
    server.shutdown_requested = 1;
}

static void usage(FILE *out) {
    fprintf(out, "Usage: kivi [options]\n"
                 "\n"
                 "A Redis-compatible in-memory key-value server.\n"
                 "\n"
                 "  --bind ADDR             address to listen on (default 127.0.0.1)\n"
                 "  --port N                TCP port, 0 for any free port (default 6379)\n"
                 "  --appendonly yes|no     enable the append-only file (default no)\n"
                 "  --appendfilename PATH   AOF path (default appendonly.aof)\n"
                 "  --appendfsync POLICY    always | everysec | no (default everysec)\n"
                 "  --maxclients N          max concurrent clients (default 10000)\n"
                 "  --timeout SECS          close idle clients after SECS, 0 = never (default 0)\n"
                 "  --hz N                  background task frequency (default 10)\n"
                 "  --loglevel LEVEL        debug | info | warning (default info)\n"
                 "  -v, --version           print the version\n"
                 "  -h, --help              show this help\n");
}

static int parse_int(const char *s, int min, int max, int *out) {
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v < min || v > max) return 0;
    *out = (int)v;
    return 1;
}

static void replace_str(char **dst, const char *src) {
    xfree(*dst);
    *dst = xmemdup(src, strlen(src));
}

int main(int argc, char **argv) {
    server_init_config(&server);
    enum {
        OPT_BIND = 1,
        OPT_PORT,
        OPT_AOF,
        OPT_AOFNAME,
        OPT_FSYNC,
        OPT_MAXCLIENTS,
        OPT_TIMEOUT,
        OPT_HZ,
        OPT_LOGLEVEL
    };
    static const struct option opts[] = {
        {"bind", required_argument, NULL, OPT_BIND},
        {"port", required_argument, NULL, OPT_PORT},
        {"appendonly", required_argument, NULL, OPT_AOF},
        {"appendfilename", required_argument, NULL, OPT_AOFNAME},
        {"appendfsync", required_argument, NULL, OPT_FSYNC},
        {"maxclients", required_argument, NULL, OPT_MAXCLIENTS},
        {"timeout", required_argument, NULL, OPT_TIMEOUT},
        {"hz", required_argument, NULL, OPT_HZ},
        {"loglevel", required_argument, NULL, OPT_LOGLEVEL},
        {"version", no_argument, NULL, 'v'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int opt, bad = 0;
    while ((opt = getopt_long(argc, argv, "vh", opts, NULL)) != -1) {
        switch (opt) {
        case OPT_BIND: replace_str(&server.bind, optarg); break;
        case OPT_PORT: bad |= !parse_int(optarg, 0, 65535, &server.port); break;
        case OPT_AOF:
            if (!strcmp(optarg, "yes"))
                server.aof.enabled = 1;
            else if (!strcmp(optarg, "no"))
                server.aof.enabled = 0;
            else
                bad = 1;
            break;
        case OPT_AOFNAME: replace_str(&server.aof.filename, optarg); break;
        case OPT_FSYNC:
            if (!strcmp(optarg, "always"))
                server.aof.fsync_policy = AOF_FSYNC_ALWAYS;
            else if (!strcmp(optarg, "everysec"))
                server.aof.fsync_policy = AOF_FSYNC_EVERYSEC;
            else if (!strcmp(optarg, "no"))
                server.aof.fsync_policy = AOF_FSYNC_NO;
            else
                bad = 1;
            break;
        case OPT_MAXCLIENTS: bad |= !parse_int(optarg, 1, 1000000, &server.maxclients); break;
        case OPT_TIMEOUT: bad |= !parse_int(optarg, 0, 1000000, &server.timeout_sec); break;
        case OPT_HZ: bad |= !parse_int(optarg, 1, 500, &server.hz); break;
        case OPT_LOGLEVEL:
            if (!strcmp(optarg, "debug"))
                server.loglevel = LOG_DEBUG;
            else if (!strcmp(optarg, "info"))
                server.loglevel = LOG_INFO;
            else if (!strcmp(optarg, "warning"))
                server.loglevel = LOG_WARN;
            else
                bad = 1;
            break;
        case 'v': printf("kivi %s\n", KIVI_VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: bad = 1;
        }
        if (bad) {
            if (opt >= OPT_BIND && opt <= OPT_LOGLEVEL)
                fprintf(stderr, "kivi: invalid value '%s'\n", optarg);
            usage(stderr);
            return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "kivi: unexpected argument '%s'\n", argv[optind]);
        usage(stderr);
        return 2;
    }

    /* A random hash seed makes bucket placement unpredictable to clients. */
    uint8_t seed[16];
    if (getrandom(seed, sizeof(seed), 0) != (ssize_t)sizeof(seed)) {
        fprintf(stderr, "kivi: getrandom failed\n");
        return 1;
    }
    dict_set_hash_seed(seed);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (server_start(&server) != 0) {
        server_shutdown(&server);
        return 1;
    }
    server_run(&server);
    server_shutdown(&server);
    return 0;
}
