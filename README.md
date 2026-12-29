# mini-redis

A small in-memory key-value server in C++20 that speaks the Redis protocol, so the real `redis-cli`,
`redis-benchmark` and client libraries can talk to it. The event loop, hash table, skip list, protocol
parser and persistence are written from scratch, with no third-party libraries.

The goal is to show how a database server works below the API: how one thread serves many connections, how
data survives a crash, and what each design choice costs. It is a learning project, not a replacement for Redis.

![Terminal session: commands, a crash, and recovery](docs/demo.png)

## What it does

- **98 commands** over strings, lists, hashes, sets, sorted sets, key expiry, pub/sub and administration
- **Expiry** at the exact millisecond, without polling: an idle server uses no CPU
- **Eviction** at a memory limit: LRU, random, or nearest TTL
- **Append-only file** with three fsync policies, crash recovery, and background compaction
- **Backpressure**: a client that sends requests but never reads replies cannot fill the server's memory

## Run it

**Linux, or Windows with WSL** (Ubuntu 24.04):

```sh
sudo apt install g++ cmake ninja-build redis-tools
cmake -B build -G Ninja && cmake --build build
./build/mini-redis --appendonly yes
redis-cli set hello world        # in a second terminal
```

**Docker** (Windows, macOS or Linux):

```sh
docker compose up --build -d
docker compose exec mini-redis redis-cli set hello world
```

It uses `epoll` and `signalfd`, so there is no native Windows build. `./build/mini-redis --help` lists the
options. There is no authentication or TLS; by default it only listens on `127.0.0.1`.

On WSL, build inside the Linux file system (for example `~/mini-redis-cpp`), not under `/mnt/c`, where file
access is slow.

## How it works

```mermaid
flowchart LR
    C[clients] -->|bytes| L[epoll loop]
    L --> P[RESP parser]
    P -->|args as views| E[engine]
    E --> K[(keyspace:<br/>dict + expiry heap)]
    E -->|changes| B[AOF buffer]
    B -->|"1. write"| F[(append-only file)]
    L -->|"2. replies"| C
    F -.->|fdatasync, once a second| T[sync thread]
    K -.->|fork, copy-on-write| R[rewrite child]
    R -.->|rename| F
```

One thread runs everything except `fdatasync`. Each round of the loop reads and executes whatever has arrived,
writes the log once, and only then sends the replies. A client therefore never sees `OK` for a write that is
not in the file yet, and one write (or one fsync) covers all clients of that round.

| Path | Contents |
|---|---|
| `src/net` | event loop, connections, RESP parser |
| `src/core` | command dispatch, keyspace, expiry heap, pub/sub, configuration |
| `src/commands` | one file per data type |
| `src/ds` | hash table, skip list, ring-buffer deque, sorted set |
| `src/persistence` | append-only file, compaction, sync thread |

## Design decisions

**Hash table that resizes a little at a time.** Growing a normal hash table moves every entry at once and
freezes a single-threaded server meanwhile. Here the old and new arrays coexist and each operation moves one
bucket. Slowest single insert on the way to 4 million keys (`bench/dict_latency.cpp`):

| | total | slowest insert |
|---|---:|---:|
| `Dict` (this project) | 2.2 s | **0.7 ms** |
| `std::unordered_map`, same hash function | 3.2 s | 437 ms |

An earlier version still took 14 ms: zeroing the new bucket array was the slow part. Switching to `calloc`, which
gets lazily zeroed pages from the kernel, fixed that.

**Min-heap for expiry.** Redis samples random keys to find expired ones. Here, keys with a TTL sit in a binary
heap ordered by deadline, so `epoll_wait` can sleep exactly until the next one. The price is 16 bytes per key with a
TTL and O(log n) to set one, where Redis pays O(1).

**Sampled LRU.** Exact LRU needs a linked list through all keys, updated on every read. Evicting the longest
idle of 5 random keys needs one 4-byte timestamp per key instead.

**Skip list with spans.** Each link stores how many elements it skips, which makes `ZRANK` and
`ZRANGE` by index O(log n). A balanced tree could do the same; the skip list is simpler to get right.

**The log records effects, not requests.** `SET k v EX 60` is logged with an absolute deadline, because
replaying a relative TTL would restart it. Expired and evicted keys are logged as `DEL`, and expiry is switched
off during replay. Otherwise `INCR` on a key that has since expired would bring it back without a TTL.

**Truncation is repaired, damage is not.** A crash can cut the last command short, so an incomplete tail is
dropped. Damage before the end stops the server with the byte offset, since continuing could silently lose
everything after it.

**A failed fsync is not retried.** Linux may discard the unwritten pages, so a later success proves nothing. The
server refuses writes until a compaction has produced a complete new file. With `appendfsync always` it exits
instead of acknowledging.

**Keyed hash (SipHash).** Clients choose the keys. With a predictable hash they could aim them all at one bucket.

## Testing

```sh
ctest --test-dir build --output-on-failure
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSANITIZE=address,undefined   # or thread
```

- **Compared with real Redis.** Random commands go to mini-redis and to `redis-server`, and every reply must
  match, including error messages. Then mini-redis is killed, restarted from its log, and compared again.
- **Data structures against a model.** Random operations on the dict, skip list, heap and deque are checked
  against the standard library's containers.
- **Crashes.** The log is cut at every possible byte offset. The server is killed with `SIGKILL` while clients write
  and while a compaction runs, and every acknowledged write must still be there. A file size limit simulates a full disk.
- **Hostile clients.** Requests split into single bytes, malformed input, clients that never read.
- All suites pass under AddressSanitizer + UBSan and under ThreadSanitizer.

The kill tests found a real bug: a compaction child that outlived the server by a moment still held the listening
port, so an immediate restart failed. The child now closes inherited descriptors first.

`SIGKILL` proves that data reached the kernel, not the disk. An actual power failure has not been tested.

## Performance

Measured with `bench/compare.py` against Redis 7.0.15 (Ubuntu package) on a 4-vCPU cloud VM (Intel Xeon 2.1 GHz).
50 connections over loopback, persistence off, each server pinned to the same single core and the load generator to
two others. Median of 4 runs.

| pipeline | command | mini-redis req/s | Redis req/s | ratio | p99 ms (mini / Redis) |
|---:|---|---:|---:|---:|---:|
| 1 | SET | 104,181 | 123,635 | 0.84 | 0.49 / 0.47 |
| 1 | GET | 110,663 | 116,868 | 0.95 | 0.54 / 0.46 |
| 1 | INCR | 102,593 | 115,474 | 0.89 | 0.50 / 0.49 |
| 1 | LPUSH | 93,285 | 111,777 | 0.83 | 0.53 / 0.45 |
| 1 | HSET | 107,742 | 127,832 | 0.84 | 0.47 / 0.44 |
| 1 | ZADD | 128,272 | 113,351 | 1.13 | 0.61 / 0.59 |
| 1 | ZRANGE 100 | 64,200 | 84,393 | 0.76 | 0.50 / 0.46 |
| 16 | SET | 1,059,176 | 798,463 | 1.33 | 0.92 / 1.17 |
| 16 | GET | 1,085,048 | 833,374 | 1.30 | 0.88 / 1.16 |
| 16 | INCR | 1,197,839 | 894,220 | 1.34 | 0.81 / 1.09 |
| 16 | LPUSH | 1,669,918 | 1,481,626 | 1.13 | 0.40 / 0.70 |
| 16 | HSET | 1,308,407 | 918,378 | 1.42 | 0.76 / 1.09 |
| 16 | ZADD | 308,614 | 325,203 | 0.95 | 2.87 / 2.78 |
| 16 | ZRANGE 100 | 217,077 | 187,784 | 1.16 | 2.90 / 5.25 |

**Without pipelining, Redis is faster on most commands**, by up to 24%. System calls dominate there and
both servers make the same ones. With 16 commands per round trip, mini-redis is ahead on most of them. That is not
because it is a better server: Redis does more for every command (access control, latency tracking, replication
hooks, several protocol versions). Results on a shared VM vary from run to run, so treat differences under about 10% as noise.

**Redis uses less memory.** One million `SET`s with 11-byte keys and 32-byte values cost 152 bytes per key here
and 120 in Redis. For a hash with three short fields it is 464 bytes against 107, because Redis stores small
collections as one packed block.

## Limits

- No replication, clustering, transactions, Lua, streams, blocking commands (`BLPOP`), RESP3 or RDB snapshots.
- Every collection uses the full data structure, even with three elements. Redis packs small ones tightly.
- Deleting a huge collection blocks the loop; Redis can free it in the background (`UNLINK` here equals `DEL`).
- Compaction keeps the writes made while it runs in memory, and appends them in one blocking step at the end.
- Commands behave like Redis 7.0, but only the options listed in `src/commands` exist.

## References

[Redis protocol](https://redis.io/docs/latest/develop/reference/protocol-spec/) ·
[Redis persistence](https://redis.io/docs/latest/operate/oss_and_stack/management/persistence/) ·
[Skip Lists, W. Pugh](https://doi.org/10.1145/78973.78977) ·
[SipHash](https://www.aumasson.jp/siphash/siphash.pdf)

The `SCAN` cursor uses the reversed-bit counting idea Pieter Noordhuis designed for Redis. No Redis source code
is used in this repository.

## License

[MIT](LICENSE)
