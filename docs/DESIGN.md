# Design notes

This document explains why kivi is built the way it is. Each section names the problem, the
choice made, and what it costs.

## One thread, one event loop

Most requests to an in-memory store finish in well under a microsecond, so the cost is in
system calls and the network, not computation. A single thread with `epoll` avoids locks
entirely, which keeps every command atomic for free (an `INCR` can never interleave with
another). The cost is that one slow command (for example `KEYS *` on millions of keys) blocks
everyone, the same trade-off Redis makes.

The loop uses level-triggered `epoll`. Every client is always registered for `EPOLLIN`;
`EPOLLOUT` is added only while a client has output that the kernel would not take, and removed
as soon as it drains. This avoids a wakeup storm from sockets that are always writable.

## Replies are written before sleeping, after the AOF

Commands only append replies to a per-client buffer and put the client on a pending list. Just
before calling `epoll_wait`, the loop:

1. writes the AOF buffer to the file (and calls `fdatasync` for `appendfsync always`), then
2. writes every pending client's replies.

So a pipeline of 1,000 commands from one client becomes one `read()`, one AOF `write()` and
one `send()`, and a client is never told `OK` for a write that has not reached the file.
Only clients whose socket buffer is full fall back to `EPOLLOUT`.

## Parsing without copying

`resp_parse` returns argument slices that point into the client's read buffer. Command
implementations copy only what they keep (a key or value stored in the dict); everything else,
like the command name or a `GET` key, is used in place.

If a command is incomplete, the parser reports `RESP_INCOMPLETE` and consumes nothing. The
next read appends to the buffer and parsing starts again from the beginning of that command.
This sounds wasteful, but only the short header lines (`*3\r\n`, `$5\r\n`) are rescanned; bulk
payloads are skipped by their declared length. The parser also bounds every header line to 32
bytes and grows its argument array as arguments actually arrive, so `*1000000\r\n` followed by
nothing does not allocate a million slots.

## Hash table

`dict.c` is a chained hash table whose size is a power of two (so the bucket is `hash & mask`).
When the number of keys reaches the number of buckets, a table twice the size is allocated and
`rehashidx` starts walking the old table. Every lookup, insert or delete moves one bucket, and
the cron spends up to 1 ms per tick moving more. During rehashing, lookups check both tables
and inserts go to the new one. Resizing a table with millions of keys therefore never causes a
latency spike.

Iterators pause rehashing while they are active, so entries are never moved under them, and
they read the next pointer before returning an entry, so the current entry can be deleted.

Keys are hashed with SipHash-1-3 under a random 128-bit key read from `getrandom()` at
startup. With a fixed, non-keyed hash, an attacker can precompute many keys that land in the
same bucket and turn every lookup into a linear scan. The unit tests check the implementation
against the SipHash reference vectors.

The table shrinks again when less than 1/8 of the buckets are used.

## Expiry

Expiry times live in a second dict (`expires`) keyed by the same key, holding an absolute
Unix time in milliseconds. Keeping them apart from the values means only keys with a TTL pay
for one.

- **Lazy:** every lookup checks the deadline and deletes an expired key before answering.
- **Active:** ten times a second the cron samples 20 random keys from `expires`, deletes the
  expired ones, and repeats while more than 25% of the sample was expired, up to 1 ms. That
  keeps the expired share of memory around 25% at most, without ever scanning the whole table.

## Persistence

Write commands call `propagate()` with the exact arguments to log. Commands that take relative
times are rewritten to absolute ones: `SET k v EX 60` is logged as `SET k v` followed by
`PEXPIREAT k <deadline>`. Replaying the file an hour later must not give the key another 60
seconds.

While the file is replayed, keys are never deleted for being expired. Otherwise a sequence
like `SET n 1`, `PEXPIREAT n <past>`, `INCR n` would delete `n` at the second command and
re-create it without a TTL at the third. Expired keys are instead cleaned up normally once
loading finishes. There is an integration test for exactly this case.

On startup:

- a command cut off at the end of the file (a crash during `write()`) is logged and truncated
  away, and the server starts;
- anything else that does not parse, or a command that fails on replay, stops the server
  with the byte offset, because silently skipping data would be worse.

### Background rewrite

The log only grows (`INCR` 2,000 times is 2,000 entries). `BGREWRITEAOF` compacts it:

1. The parent flushes its AOF buffer and calls `fork()`.
2. The child sees a frozen copy of the dataset through copy-on-write pages, writes one `SET`
   or a few `RPUSH` commands per key plus `PEXPIREAT` where needed, `fsync`s, and exits.
3. Meanwhile the parent keeps serving clients. Each write is appended both to the current AOF
   and to a rewrite buffer.
4. When the cron reaps the child, the parent appends the rewrite buffer to the child's file,
   `fdatasync`s it, `rename()`s it over the old AOF, and `fsync`s the directory. The rename is
   atomic: a crash at any point leaves either the old file or the new one, both complete.

While the child runs, table resizing is paused (except at a 5x overload) because moving
entries touches pages and forces the kernel to copy them for the child.

## Memory accounting

All allocations go through `xmalloc`/`xfree`, which track `malloc_usable_size()` of each block.
`INFO memory` reports the result, and the unit test runner fails if the counter is not zero at
the end, which catches leaks without needing Valgrind.

## Limits that protect the server

| Limit | Value | Why |
|---|---|---|
| Bulk string | 512 MiB | Same as Redis |
| Arguments per command | 1,048,576 | Bounds the parser's work |
| Inline command | 64 KiB | An endless line without `\n` is an error, not a buffer |
| Query buffer | 1 GiB | Closes clients that send without reading |
| Reply buffer | 512 MiB | Closes clients that request without reading |
| Writes per event | 1 MiB | One client with a huge reply can't starve the others |
