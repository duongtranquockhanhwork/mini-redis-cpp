# mini-redis

An in-memory key-value server in C++20 that speaks the Redis protocol, so the real `redis-cli`, `redis-benchmark`
and the client libraries for Python, Node.js and Go work with it. The event loop, hash table, skip list, protocol
parser, persistence and replication are written from scratch, with no third-party libraries.

The goal is to show how a database server works below the API: how one thread serves many connections, how data
survives a crash, how a second server keeps up with the first, and what each design choice costs. It is a learning
project, not a replacement for Redis.

![The status page in a browser: commands per second, memory, most used commands and replicas](docs/status.png)

## What it does

- **164 commands** over strings, lists, hashes, sets, sorted sets, key expiry, pub/sub and administration
- **Transactions**: `MULTI`, `EXEC`, and `WATCH` for optimistic locking
- **Blocking commands**: `BLPOP`, `BRPOP`, `BLMOVE`, `BZPOPMIN` and others, for job queues
- **Replication**: copies on other servers that continue after a lost connection and can take over
- **Append-only file** with three fsync policies, crash recovery, and background compaction
- **Expiry** at the exact millisecond, without polling: an idle server uses no CPU
- **Eviction** at a memory limit: LRU, random, or nearest TTL
- **Both protocol versions** (RESP2 and RESP3), password, slow log, `MONITOR`, `COMMAND DOCS`
- **Status page** for the browser, on the same port

![Terminal session: commands, a crash, and recovery](docs/demo.png)

## Run it

**Docker** (Windows, macOS or Linux):

```sh
docker compose up --build -d
docker compose exec mini-redis redis-cli set hello world
```

**Linux, or Windows with WSL** (Ubuntu 24.04):

```sh
sudo apt install g++ cmake ninja-build redis-tools
cmake -B build -G Ninja && cmake --build build
./build/mini-redis --appendonly yes
redis-cli set hello world        # in a second terminal
```

Then open **http://localhost:6379** to watch it work.

It uses `epoll` and `signalfd`, so there is no native Windows build. On WSL, build inside the Linux file system
(for example `~/mini-redis-cpp`), not under `/mnt/c`, where file access is slow.

`./build/mini-redis --help` lists the options. They can also be in a file with one `name value` per line:
`./build/mini-redis my.conf`. By default the server only listens on `127.0.0.1`. To open it to a network, set
`--requirepass`; there is no TLS.

**From a program**, with the usual library:

```python
import redis

db = redis.Redis(decode_responses=True)
with db.pipeline(transaction=True) as p:
    p.decrby("account:an", 50)
    p.incrby("account:binh", 50)
    p.execute()
```

**With a replica**: `docker compose --profile replica up --build -d` starts a copy on port 6380. By hand:

```sh
./build/mini-redis --port 6380 --replicaof localhost 6379
redis-cli -p 6380 get hello             # world
redis-cli -p 6380 replicaof no one      # when the first server is gone: take over
```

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
    K -.->|fork, copy-on-write| R[snapshot child]
    R -.->|rename| F
    E -->|the same changes| S[change stream]
    S --> O[replicas]
    R -.->|first copy| O
```

One thread runs everything except `fdatasync`. Each round of the loop reads and executes whatever has arrived,
writes the log once, and only then sends the replies. A client therefore never sees `OK` for a write that is not in
the file yet, and one write (or one fsync) covers all clients of that round.

| Path | Contents |
|---|---|
| `src/net` | event loop, connections, RESP parser, status page |
| `src/core` | command dispatch, transactions, blocked clients, keyspace, expiry heap, pub/sub, configuration |
| `src/commands` | one file per data type |
| `src/ds` | hash table, skip list, ring-buffer deque, sorted set |
| `src/persistence` | append-only file, compaction, sync thread |
| `src/replication` | change stream, both sides of a replica's connection |
| `web` | the status page; CMake puts it into the program |

## Design decisions

**Hash table that resizes a little at a time.** Growing a normal hash table moves every entry at once and freezes a
single-threaded server meanwhile. Here the old and new arrays coexist and each operation moves one bucket. Slowest
single insert on the way to 4 million keys (`bench/dict_latency.cpp`):

| | total | slowest insert |
|---|---:|---:|
| `Dict` (this project) | 1.8 s | **0.7 ms** |
| `std::unordered_map`, same hash function | 2.7 s | 354 ms |

An earlier version still took 14 ms: zeroing the new bucket array was the slow part. Switching to `calloc`, which
gets lazily zeroed pages from the kernel, fixed that.

**Min-heap for expiry.** Redis samples random keys to find expired ones. Here, keys with a TTL sit in a binary heap
ordered by deadline, so `epoll_wait` can sleep exactly until the next one. The price is 16 bytes per key with a TTL
and O(log n) to set one, where Redis pays O(1).

**Sampled LRU.** Exact LRU needs a linked list through all keys, updated on every read. Evicting the longest idle
of 5 random keys needs one 4-byte timestamp per key instead.

**Skip list with spans.** Each link stores how many elements it skips, which makes `ZRANK` and `ZRANGE` by index
O(log n). A balanced tree could do the same; the skip list is simpler to get right.

**The log records effects, not requests.** `SET k v EX 60` is logged with an absolute deadline, because replaying a
relative TTL would restart it. Expired and evicted keys are logged as `DEL`, and expiry is switched off during
replay. Otherwise `INCR` on a key that has since expired would bring it back without a TTL.

**Truncation is repaired, damage is not.** A crash can cut the last command short, so an incomplete tail is
dropped. Damage before the end stops the server with the byte offset, since continuing could silently lose
everything after it.

**A failed fsync is not retried.** Linux may discard the unwritten pages, so a later success proves nothing. The
server refuses writes until a compaction has produced a complete new file. With `appendfsync always` it exits
instead of acknowledging.

**Keyed hash (SipHash).** Clients choose the keys. With a predictable hash they could aim them all at one bucket.

**Small collections are one block of bytes.** A hash, set or sorted set starts as a list of length-prefixed strings
that is searched from front to back, and becomes a real hash table or skip list when it grows. For a handful of
elements that is as fast, and takes a fraction of the memory.

**Replication is the log, sent over a socket.** Every change goes into a stream with a random name, and a position
in it is a number of bytes. A replica that reconnects says how far it got. If the last megabyte of the stream still
covers that, it gets only what it missed; if not, a forked child writes a snapshot, as for a compaction. A replica
that takes over starts a stream with a new name but remembers where the old one ended, so the other replicas can
switch to it without a full copy. Replication is asynchronous: a primary that dies can take its last few
acknowledged writes with it.

**Transactions apply as a whole everywhere.** Their changes are wrapped in `MULTI` and `EXEC` in the log and in the
stream. Whoever reads them waits for the `EXEC`, so neither a crash nor a broken connection leaves half of one
behind.

**The browser is not trusted.** Any website can make its visitors' browsers send requests to `localhost`. An HTTP
request here can only ever read the status page, which shows numbers but no keys or values. Its body is never
looked at, and the page is only served under `localhost` or an IP address, because a website could point its own
domain at `127.0.0.1`.

## Testing

```sh
ctest --test-dir build --output-on-failure
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSANITIZE=address,undefined   # or thread
```

- **Compared with real Redis.** Random commands go to mini-redis and to `redis-server`, and every reply must match,
  including error messages, in both protocol versions. Then mini-redis is killed, restarted from its log, and
  compared again. Longer runs of over a million commands gave the same replies as Redis 7.0.15.
- **Data structures against a model.** Random operations on the dict, skip list, heap and deque are checked against
  the standard library's containers.
- **Crashes.** The log is cut at every possible byte offset. The server is killed with `SIGKILL` while clients
  write and while a compaction runs, and every acknowledged write must still be there. A file size limit simulates
  a full disk.
- **Broken connections.** A proxy cuts the link between two servers after a random number of bytes. Afterwards both
  must hold the same data, without a second full copy.
- **Hostile clients.** Requests split into single bytes, malformed input, clients that never read.
- All suites pass under AddressSanitizer + UBSan and under ThreadSanitizer.

Some bugs that these tests found:

- **A client that left at the wrong moment crashed the server.** A forked child starts with a copy of every socket.
  While it holds one, closing it in the server does not remove it from `epoll`, which went on reporting events for
  a client that no longer existed. The server now waits, for a fraction of a millisecond, until the child has
  closed its copies.
- **A set intersected with itself had too many members.** Lookups move entries while the hash table grows, so
  looking something up in the table that is being walked made entries appear twice. Walking a table now pauses the
  move.
- **An immediate restart failed**, because a compaction child outlived the server by a moment and still held the
  port.

`SIGKILL` proves that data reached the kernel, not the disk. An actual power failure has not been tested.

## Performance

Measured on 30 December 2026 with `bench/compare.py` against Redis 7.0.15 (Ubuntu package) on a 4-vCPU cloud VM
(Intel Xeon 2.3 GHz). 50 connections over loopback, persistence off, each server pinned to the same single core and
the load generator to two others. Median of 4 runs.

| pipeline | command | mini-redis req/s | Redis req/s | ratio | p99 ms (mini / Redis) |
|---:|---|---:|---:|---:|---:|
| 1 | SET | 164,930 | 189,104 | 0.87 | 0.23 / 0.22 |
| 1 | GET | 158,150 | 191,452 | 0.83 | 0.24 / 0.20 |
| 1 | INCR | 166,003 | 174,929 | 0.95 | 0.24 / 0.23 |
| 1 | LPUSH | 143,848 | 171,135 | 0.84 | 0.24 / 0.21 |
| 1 | HSET | 152,131 | 189,878 | 0.80 | 0.27 / 0.20 |
| 1 | ZADD | 176,681 | 161,560 | 1.09 | 0.37 / 0.41 |
| 1 | ZRANGE 100 | 77,462 | 99,672 | 0.78 | 0.46 / 0.41 |
| 16 | SET | 1,255,280 | 973,467 | 1.29 | 0.90 / 0.94 |
| 16 | GET | 1,527,915 | 1,066,971 | 1.43 | 0.62 / 0.87 |
| 16 | INCR | 1,534,687 | 1,257,884 | 1.22 | 0.62 / 0.80 |
| 16 | LPUSH | 2,670,324 | 1,833,604 | 1.46 | 0.28 / 0.59 |
| 16 | HSET | 1,606,452 | 1,048,170 | 1.53 | 0.61 / 0.90 |
| 16 | ZADD | 439,566 | 421,669 | 1.04 | 2.12 / 2.12 |
| 16 | ZRANGE 100 | 267,618 | 251,837 | 1.06 | 2.05 / 3.83 |

**Without pipelining, Redis is faster on most commands**: mini-redis reaches 78 to 95% of its throughput. System
calls dominate there and both servers make the same ones. With 16 commands per round trip, mini-redis is ahead.
That is not because it is a better server: Redis does more for every command, such as access control and latency
tracking. Results on a shared VM vary from run to run, so treat differences under about 10% as noise.

**Memory per key**, in bytes, for 200,000 keys with 11-character names:

| | mini-redis | Redis 7.0.15 |
|---|---:|---:|
| string of 32 bytes | 155 | 123 |
| counter | 115 | 59 |
| hash with 3 short fields | 155 | 123 |
| set of 5 words | 155 | 435 |
| sorted set of 5 words | 203 | 139 |
| list of 10 numbers | 675 | 203 |

Redis needs less for nearly everything. It stores small numbers inside the pointer to them and packs lists too,
which this project does not. The set is an exception that only holds for old versions: Redis packs small sets since
7.2.

## Limits

- No Lua scripts (`EVAL`), streams, clustering, access control lists or `WAIT`. Libraries that use scripts
  internally, such as the locks of redis-py, do not work.
- Replicas and primaries have to be mini-redis on both sides. The commands look like those of Redis, but the first
  copy is a list of commands instead of an RDB file. Taking over is a manual step.
- Deleting a huge collection blocks the loop; Redis can free it in the background (`UNLINK` here equals `DEL`).
- Compaction keeps the writes made while it runs in memory, and appends them in one blocking step at the end.
- Commands behave like Redis 7.0, but some rarely used options are missing. `redis-cli help <command>` shows what
  there is.

## References

[Redis protocol](https://redis.io/docs/latest/develop/reference/protocol-spec/) ·
[Redis persistence](https://redis.io/docs/latest/operate/oss_and_stack/management/persistence/) ·
[Skip Lists, W. Pugh](https://doi.org/10.1145/78973.78977) ·
[SipHash](https://www.aumasson.jp/siphash/siphash.pdf)

The `SCAN` cursor uses the reversed-bit counting idea Pieter Noordhuis designed for Redis. No Redis source code is
used in this repository.

## License

[MIT](LICENSE)
