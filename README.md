# kivi

[![CI](https://github.com/mertyuks3l/kivi/actions/workflows/ci.yml/badge.svg)](https://github.com/mertyuks3l/kivi/actions/workflows/ci.yml)
![C11](https://img.shields.io/badge/C-11-blue)
![License: MIT](https://img.shields.io/badge/license-MIT-green)

**Try it in your browser: [kivi.mert-yuksel.com](https://kivi.mert-yuksel.com)**, kivi's own C code
compiled to WebAssembly behind a `redis-cli`-style terminal.

**kivi** is a Redis-compatible in-memory key-value server written from scratch in C, with no
dependencies beyond libc and Linux. It speaks the Redis wire protocol (RESP), so the official
`redis-cli`, `redis-benchmark` and any Redis client library can talk to it.

It's a learning project built to production habits: a single-threaded `epoll` event loop, a
zero-copy protocol parser, its own hash table with incremental rehashing, key expiry, and
crash-safe persistence with an append-only file that is compacted in the background by a
`fork()`ed child.

```
$ ./build/kivi --appendonly yes
1297:M 18 Dec 2026 11:23:52.150 * kivi 0.1.0 ready to accept connections on 127.0.0.1:6379 (aof everysec)

$ redis-cli
127.0.0.1:6379> SET session abc123 EX 60
OK
127.0.0.1:6379> TTL session
(integer) 60
127.0.0.1:6379> RPUSH queue job1 job2 job3
(integer) 3
127.0.0.1:6379> LPOP queue
"job1"
127.0.0.1:6379> BGREWRITEAOF
Background append only file rewriting started
```

## Highlights

- **Event-driven networking.** One thread multiplexes thousands of non-blocking sockets with
  `epoll`. Clients can pipeline: every complete command in the read buffer runs in one pass,
  and replies are batched into a single `send()`. Large replies that don't fit in the socket
  buffer switch that client to `EPOLLOUT` until drained.
- **Zero-copy, restartable RESP parser.** Arguments are slices into the read buffer, so a
  command is never copied before it runs. A command split across any number of TCP reads is
  simply re-parsed when more bytes arrive. Lengths are validated before anything is
  allocated, so a client cannot make the server reserve memory it never sends.
- **Hash table with incremental rehashing.** Growing the table never blocks: a second table is
  allocated and buckets move a few at a time on each operation and in a 1 ms background
  slice. Keys are hashed with seeded **SipHash-1-3**, so clients can't craft colliding keys to
  slow the server down (hash flooding).
- **Expiry, lazily and actively.** A key is checked on every access, and a background job
  samples keys with a TTL and keeps deleting while more than 25% of the sample was expired,
  within a 1 ms budget, so memory is reclaimed even for keys nobody reads again.
- **Durable append-only file.** Writes are logged as RESP and replayed on startup. Replies are
  sent only after the AOF write (and `fsync` with `appendfsync always`), so a client never sees
  `OK` for data that isn't in the file. A crash in the middle of a write leaves a partial
  command, which is detected and trimmed on the next start.
- **Background AOF compaction.** `BGREWRITEAOF` forks a child that writes a minimal snapshot of
  the dataset from copy-on-write memory while the parent keeps serving clients and buffers new
  writes. The buffer is appended to the snapshot and the file is swapped in with an atomic
  `rename()`. Table resizing is paused while the child runs to limit copy-on-write.
- **Tested like a server.** 23 unit test cases (30,000+ assertions) and 43 end-to-end tests
  against real server processes: pipelining, byte-by-byte input, 50 concurrent clients, crash
  recovery after `SIGKILL`, truncated and corrupt AOFs, and compatibility with the official
  `redis-cli` and `redis-benchmark`. CI runs it all under gcc, clang, AddressSanitizer + UBSan
  (with leak checks on the live server) and Valgrind.

## Supported commands

| Group | Commands |
|---|---|
| Strings | `SET` (with `EX` `PX` `NX` `XX` `GET` `KEEPTTL`), `GET`, `MGET`, `MSET`, `INCR`, `DECR`, `INCRBY`, `DECRBY`, `APPEND`, `STRLEN` |
| Lists | `LPUSH`, `RPUSH`, `LPOP`, `RPOP` (with count), `LLEN`, `LINDEX`, `LRANGE` |
| Keys | `DEL`, `UNLINK`, `EXISTS`, `TYPE`, `RENAME`, `KEYS` (glob patterns) |
| Expiry | `EXPIRE`, `PEXPIRE`, `EXPIREAT`, `PEXPIREAT`, `TTL`, `PTTL`, `PERSIST` |
| Server | `PING`, `ECHO`, `INFO`, `DBSIZE`, `FLUSHALL`, `FLUSHDB`, `BGREWRITEAOF`, `CONFIG GET`, `SELECT 0`, `COMMAND`, `QUIT`, `SHUTDOWN` |

Reply types and error codes (`ERR`, `WRONGTYPE`) match Redis, so client libraries behave the same way.

## Build and run

Requires Linux, a C11 compiler and `make`. Tests need Python 3 (standard library only).

```sh
make                       # builds ./build/kivi
./build/kivi --help
./build/kivi --port 6379 --appendonly yes --appendfsync everysec
```

| Option | Default | Meaning |
|---|---|---|
| `--bind ADDR` | `127.0.0.1` | Numeric address to listen on (`0.0.0.0` for all interfaces) |
| `--port N` | `6379` | TCP port (`0` picks a free one) |
| `--appendonly yes\|no` | `no` | Enable the append-only file |
| `--appendfilename PATH` | `appendonly.aof` | AOF location |
| `--appendfsync always\|everysec\|no` | `everysec` | When to `fsync` the AOF |
| `--maxclients N` | `10000` | Refuse connections beyond this |
| `--timeout SECS` | `0` | Close clients idle this long (`0` = never) |
| `--loglevel debug\|info\|warning` | `info` | Log verbosity |

## Tests

```sh
make test                  # unit tests + integration tests
make SANITIZE=1 test       # the same under AddressSanitizer + UndefinedBehaviorSanitizer
make format-check          # clang-format
```

- `tests/unit/` (C): string conversion edge cases, glob matching (including a pathological
  pattern that would be exponential with naive backtracking), SipHash against the reference
  vectors, hash table growth/shrink/iteration during rehash, the ring-buffer list, every split
  point of a RESP command, and expiry. The runner also fails if any byte of memory is leaked.
- `tests/integration/` (Python): starts real server processes and checks command semantics,
  pipelining 10,000 commands, 4 MiB values, concurrency, `maxclients`, idle timeouts,
  restart and crash recovery, TTLs surviving downtime correctly, and AOF rewrite while
  clients keep writing.

## Performance

`make bench` runs `redis-benchmark` against kivi and, if installed, against `redis-server`
7.0 with the same settings (persistence off, 50 clients, 200,000 requests, localhost):

| Command | Pipeline | kivi req/s | Redis req/s |
|---|---|---|---|
| SET | 1 | 116,009 | 117,647 |
| GET | 1 | 106,895 | 124,688 |
| INCR | 1 | 112,613 | 130,039 |
| LPUSH | 1 | 107,411 | 117,647 |
| LPOP | 1 | 104,384 | 124,456 |
| SET | 16 | 2,040,816 | 1,785,714 |
| GET | 16 | 1,818,182 | 2,040,816 |
| INCR | 16 | 2,197,802 | 2,000,000 |
| LPUSH | 16 | 2,150,538 | 1,818,182 |

Measured on a shared 4-vCPU cloud VM (Xeon @ 2.30 GHz), so expect run-to-run noise of
±10%. Without pipelining both servers are bound by system-call and network overhead and kivi
reaches roughly 80–100% of Redis. With pipelining they are in the same range. This is not an
apples-to-apples race: Redis does far more per command (many more data types, memory-optimized
encodings, replication hooks, keyspace events).

## How it works

```
             ┌──────────────────────── event loop (server.c) ────────────────────────┐
 clients ──► │ epoll_wait ─► read ─► resp_parse ─► command table ─► db / dict        │
             │                         (resp.c)     (commands.c)    (db.c, dict.c)   │
             │                                           │                           │
             │                                           ▼ propagate()               │
             │ before sleep:  1. flush AOF buffer ──► appendonly.aof (aof.c)        │
             │                2. write queued replies ──► clients                    │
             │ cron (10 Hz):  active expiry, incremental rehash, everysec fsync,     │
             │                reap the BGREWRITEAOF child, idle timeouts             │
             └────────────────────────────────────────────────────────────────────────┘
```

| File | Responsibility |
|---|---|
| `src/server.c` | Sockets, `epoll` loop, client lifecycle, write batching, cron |
| `src/resp.c` | RESP parsing (multibulk and inline) and reply encoding |
| `src/commands.c` | Command table and implementations |
| `src/db.c` | Keyspace and expiry (lazy and active) |
| `src/dict.c` | Hash table with incremental rehashing, safe iterators, random sampling |
| `src/siphash.c` | SipHash-1-3 / 2-4 |
| `src/aof.c` | AOF logging, replay, truncation recovery, fork-based rewrite |
| `src/list.c`, `src/object.c` | Ring-buffer deque; string and list values |
| `src/buf.c`, `src/mem.c`, `src/util.c` | Byte buffers, tracked allocation, parsing helpers |

More detail on each decision is in [docs/DESIGN.md](docs/DESIGN.md).

## Browser demo

[kivi.mert-yuksel.com](https://kivi.mert-yuksel.com) runs kivi in the browser. `web/build.sh`
compiles the core (`resp.c`, `commands.c`, `db.c`, `dict.c`, `siphash.c`, `list.c`, `object.c`,
`buf.c`, `mem.c`, `util.c`) unchanged to `wasm32-wasi` with Zig's clang (`pip install ziglang`) and
inlines it into one page, `web/dist/index.html`. The parts that need an operating system are
replaced by `web/kivi_wasm.c`: input comes from JavaScript instead of `epoll`, the AOF is kept in
memory (and in the browser's `localStorage`), and `BGREWRITEAOF` writes its snapshot straight
away because a browser can't `fork()`. `web/kivi.js` splits and prints commands the way
`redis-cli` does, and `node web/test.js` checks the build.

The page is served by GitHub Pages from the `gh-pages` branch.

## Limitations

kivi is deliberately small. It has one database, strings and lists only (no hashes, sets or
sorted sets), no replication, no RDB snapshots, no Pub/Sub, transactions or Lua, no RESP3, and
no `AUTH`/TLS, so it should only listen on trusted interfaces. `fsync` for `everysec` runs on
the main thread rather than a background thread.

## License

MIT, see [LICENSE](LICENSE).
