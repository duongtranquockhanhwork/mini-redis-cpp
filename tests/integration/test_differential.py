"""Sends the same random commands to mini-redis and to a real Redis server and
compares every reply. Skipped when redis-server is not installed.

SEED=123 STEPS=100000 python3 test_differential.py   # reproduce or go longer
"""

import os
import random
import shutil
import unittest

from harness import ReplyError, Server, Set

SEED = int(os.environ.get("SEED", random.randrange(2**32)))
STEPS = int(os.environ.get("STEPS", 60_000))
BATCH = 200

# Replies whose order Redis leaves unspecified.
UNORDERED = {"KEYS", "SMEMBERS", "SPOP", "SINTER", "SUNION", "SDIFF", "HKEYS", "HVALS"}
# Two servers do not run a command in the same millisecond.
TOLERANCE = {"TTL": 1, "EXPIRETIME": 1, "PTTL": 1000, "PEXPIRETIME": 1000}


class Near:
    """Equal to every number that is close enough."""

    def __init__(self, value, tolerance):
        self.value, self.tolerance = value, tolerance

    def __eq__(self, other):
        return isinstance(other, Near) and abs(self.value - other.value) <= self.tolerance

    def __repr__(self):
        return f"about {self.value}"


class Generator:
    """Few keys and values, so that commands collide and hit existing data."""

    def __init__(self, rng):
        self.rng = rng

    def key(self):
        # Prefixes mostly keep types apart; the shared key provokes WRONGTYPE.
        return self.rng.choice("abcd")

    def typed(self, prefix):
        return "shared" if self.rng.random() < 0.05 else f"{prefix}:{self.key()}"

    def index(self):
        return self.rng.choice([-100, -5, -3, -2, -1, 0, 1, 2, 3, 5, 100])

    def number(self):
        return self.rng.choice([0, 1, -1, 7, -20, 2**62, -(2**62), 2**63 - 1, "x", "1.5", ""])

    def decimal(self):
        return self.rng.choice(["0.1", "0.2", "-1.5", "3", "1e3", "2.50", "1e4000", "inf", "x", "", " 1"])

    def value(self):
        return self.rng.choice(["", "v", "hello world", "10", "-3", "2.5", "a\r\nb", "x" * 100])

    def member(self):
        # Rarely long: that makes a collection change its internal form.
        return "long" * 20 if self.rng.random() < 0.005 else f"m{self.rng.randrange(12)}"

    def score(self):
        return self.rng.choice([0, 1, 1, 2, 3, -1, 0.5, 2.25, "inf", "-inf", 1000000, "bad"])

    def bound(self):
        return self.rng.choice(["-inf", "+inf", "0", "1", "(1", "2.25", "(3", "-1", "(bad"])

    def name_bound(self):
        return self.rng.choice(["-", "+", "[m1", "(m1", "[m3", "(m7", "[", "[m250", "bad", ""])

    def many(self, make, low=1, high=4):
        return [make() for _ in range(self.rng.randint(low, high))]

    def crowd(self):
        # Enough members to outgrow the compact form of small collections.
        return [f"m{n}" for n in self.rng.sample(range(400), self.rng.randint(30, 200))]

    def pairs(self, a, b):
        return [x for _ in range(self.rng.randint(1, 3)) for x in (a(), b())]

    def maybe(self, *options):
        return [o for o in options if self.rng.random() < 0.25]

    def limit(self):
        if self.rng.random() < 0.6:
            return []
        return ["LIMIT", self.rng.choice([-1, 0, 1, 3]), self.rng.choice([-1, 0, 2, 100])]

    def sources(self, *prefixes):
        """numkeys key [key ...], sometimes with a wrong number."""
        keys = self.many(lambda: self.typed(self.rng.choice(prefixes)), 1, 3)
        return [self.rng.choice([len(keys)] * 12 + [0, -1, 9, "x"]), *keys]

    def combination(self):
        sources = self.sources("z", "z", "t")
        weights = ["WEIGHTS", *(self.rng.choice([1, 2, 0.5, -1, "inf", 0, "x"]) for _ in sources[1:])]
        aggregate = ["AGGREGATE", self.rng.choice(["SUM", "MIN", "MAX", "max", "avg"])]
        return [*sources, *(weights if self.rng.random() < 0.4 else []),
                *(aggregate if self.rng.random() < 0.4 else [])]

    def command(self):
        r = self.rng
        s, l, h, t, z = (self.typed(p) for p in "slhtz")
        # Members of n all have the same score, as ranges by name require.
        n = f"n:{self.key()}"
        anything = self.typed(r.choice("slhtz"))
        sides = [r.choice(["LEFT", "RIGHT", "left", "RIGHT", "up"]) for _ in range(2)]
        choices = [
            lambda: ["SET", s, self.value(), *self.maybe("NX", "XX", "GET", "KEEPTTL")],
            lambda: ["SET", s, self.value(), r.choice(["EX", "PX"]), r.choice([1000, 5_000_000, 0, -1, "x"])],
            lambda: ["SETEX", s, r.choice([1000, 0]), self.value()],
            lambda: ["SETNX", s, self.value()],
            lambda: ["GET", s], lambda: ["GETDEL", s], lambda: ["GETSET", s, self.value()],
            lambda: ["GETEX", s, *r.choice([[], ["PERSIST"], ["EX", 1000], ["PXAT", 1], ["EX", "x"], ["EX"]])],
            lambda: ["MGET", *self.many(lambda: self.typed(r.choice("sl")))],
            lambda: ["MSET", *self.pairs(lambda: self.typed("s"), self.value)],
            lambda: ["MSETNX", *self.pairs(lambda: self.typed("s"), self.value)],
            lambda: ["APPEND", s, self.value()], lambda: ["STRLEN", s],
            lambda: ["GETRANGE", s, self.index(), self.index()],
            lambda: ["SUBSTR", s, self.index(), self.index()],
            lambda: ["SETRANGE", s, r.choice([0, 1, 5, 20, -1, 2**29, "x"]), r.choice(["", "ab", "xyz"])],
            lambda: ["INCR", s], lambda: ["DECR", s],
            lambda: ["INCRBY", s, self.number()], lambda: ["DECRBY", s, self.number()],
            lambda: ["INCRBYFLOAT", s, self.decimal()],

            lambda: ["LPUSH", l, *self.many(self.value)], lambda: ["RPUSH", l, *self.many(self.value)],
            lambda: ["LPUSHX", l, self.value()], lambda: ["RPUSHX", l, self.value()],
            lambda: ["LPOP", l], lambda: ["RPOP", l],
            lambda: ["LPOP", l, r.choice([0, 1, 3, -1])], lambda: ["RPOP", l, r.choice([0, 2])],
            lambda: ["LLEN", l], lambda: ["LRANGE", l, self.index(), self.index()],
            lambda: ["LINDEX", l, self.index()], lambda: ["LSET", l, self.index(), self.value()],
            lambda: ["LTRIM", l, self.index(), self.index()],
            lambda: ["LREM", l, r.choice([-2, -1, 0, 1, 2]), self.value()],
            lambda: ["LINSERT", l, r.choice(["BEFORE", "after", "x"]), self.value(), self.value()],
            lambda: ["LPOS", l, self.value(), *r.choice([[], ["RANK", r.choice([1, 2, -1, -2, 0, "x"])]]),
                     *r.choice([[], ["COUNT", r.choice([0, 1, 2, -1])]]),
                     *r.choice([[], [], ["MAXLEN", r.choice([0, 2, -1])]])],
            lambda: ["LMOVE", l, self.typed("l"), *sides], lambda: ["RPOPLPUSH", l, self.typed("l")],
            lambda: ["BLPOP", l, self.typed("l"), r.choice(["0.001", "0.001", "-1", "x"])],
            lambda: ["BRPOP", l, "0.001"], lambda: ["BLMOVE", l, self.typed("l"), *sides, "0.001"],
            lambda: ["BRPOPLPUSH", l, self.typed("l"), "0.001"],

            lambda: ["HSET", h, *self.pairs(self.member, self.value)],
            lambda: ["HSET", h, self.member()],
            lambda: ["HSET", h, *(x for m in self.crowd() for x in (m, m))],
            lambda: ["HMSET", h, *self.pairs(self.member, self.value)],
            lambda: ["HSETNX", h, self.member(), self.value()],
            lambda: ["HGET", h, self.member()], lambda: ["HMGET", h, *self.many(self.member)],
            lambda: ["HDEL", h, *self.many(self.member)], lambda: ["HDEL", h, *self.crowd()],
            lambda: ["HGETALL", h], lambda: ["HKEYS", h], lambda: ["HVALS", h], lambda: ["HLEN", h],
            lambda: ["HEXISTS", h, self.member()], lambda: ["HSTRLEN", h, self.member()],
            lambda: ["HINCRBY", h, self.member(), self.number()],
            lambda: ["HINCRBYFLOAT", h, self.member(), self.decimal()],
            lambda: ["HSCAN", h, 0, "COUNT", 10000, *r.choice([[], ["MATCH", "m1*"]])],
            lambda: ["HRANDFIELD", h, 0], lambda: ["HRANDFIELD", h, 1, "x"],

            lambda: ["SADD", t, *self.many(self.member)], lambda: ["SREM", t, *self.many(self.member)],
            lambda: ["SADD", t, *self.crowd()], lambda: ["SREM", t, *self.crowd()],
            lambda: ["SISMEMBER", t, self.member()], lambda: ["SMISMEMBER", t, *self.many(self.member)],
            lambda: ["SCARD", t], lambda: ["SMEMBERS", t],
            lambda: ["SMOVE", t, self.typed("t"), self.member()],
            lambda: ["SPOP", t, 1000], lambda: ["SPOP", t, -1], lambda: ["SRANDMEMBER", t, "x"],
            lambda: [r.choice(["SINTER", "SUNION", "SDIFF"]), *self.many(lambda: self.typed("t"))],
            lambda: [r.choice(["SINTERSTORE", "SUNIONSTORE", "SDIFFSTORE"]), self.typed("t"),
                     *self.many(lambda: self.typed("t"))],
            lambda: ["SINTERCARD", *self.sources("t"), *r.choice([[], ["LIMIT", r.choice([0, 2, -1])]])],
            lambda: ["SSCAN", t, 0, "COUNT", 10000, *r.choice([[], ["MATCH", "m1*"]])],

            lambda: ["ZADD", z, *self.maybe("NX", "XX", "GT", "LT", "CH"), *self.pairs(self.score, self.member)],
            lambda: ["ZADD", z, *self.maybe("XX", "GT"), "INCR", self.score(), self.member()],
            lambda: ["ZADD", z, *(x for m in self.crowd() for x in (r.randrange(50), m))],
            lambda: ["ZADD", n, *(x for m in self.crowd() for x in (0, m))],
            lambda: ["ZADD", n, 0, self.member()],
            lambda: ["ZINCRBY", z, self.score(), self.member()],
            lambda: ["ZREM", z, *self.many(self.member)], lambda: ["ZREM", z, *self.crowd()],
            lambda: ["ZSCORE", z, self.member()], lambda: ["ZMSCORE", z, *self.many(self.member)],
            lambda: ["ZCARD", z], lambda: ["ZRANK", z, self.member()], lambda: ["ZREVRANK", z, self.member()],
            lambda: ["ZCOUNT", z, self.bound(), self.bound()],
            lambda: ["ZLEXCOUNT", n, self.name_bound(), self.name_bound()],
            lambda: ["ZRANGE", z, self.index(), self.index(), *self.maybe("REV", "WITHSCORES"), *self.limit()],
            lambda: ["ZRANGE", z, self.bound(), self.bound(), "BYSCORE", *self.maybe("REV", "WITHSCORES"),
                     *self.limit()],
            lambda: ["ZRANGE", n, self.name_bound(), self.name_bound(), "BYLEX",
                     *self.maybe("REV", "WITHSCORES"), *self.limit()],
            lambda: ["ZRANGESTORE", self.typed("z"), z, self.index(), self.index(), *self.maybe("REV")],
            lambda: ["ZRANGESTORE", self.typed("z"), z, self.bound(), self.bound(), "BYSCORE", *self.limit()],
            lambda: ["ZREVRANGE", z, self.index(), self.index(), *self.maybe("WITHSCORES")],
            lambda: ["ZRANGEBYSCORE", z, self.bound(), self.bound(), *self.maybe("WITHSCORES"), *self.limit()],
            lambda: ["ZREVRANGEBYSCORE", z, self.bound(), self.bound(), *self.limit()],
            lambda: ["ZRANGEBYLEX", n, self.name_bound(), self.name_bound(), *self.limit()],
            lambda: ["ZREVRANGEBYLEX", n, self.name_bound(), self.name_bound(), *self.limit()],
            lambda: ["ZREMRANGEBYSCORE", z, self.bound(), self.bound()],
            lambda: ["ZREMRANGEBYRANK", z, self.index(), self.index()],
            lambda: ["ZREMRANGEBYLEX", n, self.name_bound(), self.name_bound()],
            lambda: ["ZPOPMIN", z, *self.maybe(2)], lambda: ["ZPOPMAX", z, *self.maybe(2)],
            lambda: ["BZPOPMIN", z, self.typed("z"), "0.001"], lambda: ["BZPOPMAX", z, "0.001"],
            lambda: ["ZSCAN", z, 0, "COUNT", 10000, *r.choice([[], ["MATCH", "m1*"]])],
            lambda: [r.choice(["ZUNION", "ZINTER"]), *self.combination(), *self.maybe("WITHSCORES")],
            lambda: [r.choice(["ZUNIONSTORE", "ZINTERSTORE"]), self.typed("z"), *self.combination()],
            lambda: ["ZDIFF", *self.sources("z", "t"), *self.maybe("WITHSCORES")],
            lambda: ["ZDIFFSTORE", self.typed("z"), *self.sources("z")],
            lambda: ["ZINTERCARD", *self.sources("z"), *r.choice([[], ["LIMIT", r.choice([0, 2, -1])]])],

            lambda: ["DEL", *self.many(lambda: self.typed(r.choice("slhtz")), 1, 2)],
            lambda: ["EXISTS", anything, anything], lambda: ["TOUCH", anything], lambda: ["TYPE", anything],
            lambda: ["EXPIRE", anything, r.choice([1000, 90000, 0, -5, "x", 2**62]), *self.maybe("NX", "XX")],
            # GT and LT compare deadlines, so they need absolute ones: the two
            # servers do not run a relative EXPIRE in the same millisecond.
            lambda: ["PEXPIREAT", anything, r.choice([1, 9 * 10**13, 10**14]),
                     *self.maybe("NX", "XX", "GT", "LT")],
            lambda: [r.choice(list(TOLERANCE)), anything], lambda: ["PERSIST", anything],
            lambda: ["RENAME", anything, self.typed(r.choice("slhtz"))],
            lambda: ["RENAMENX", anything, self.typed(r.choice("slhtz"))],
            lambda: ["COPY", anything, self.typed(r.choice("slhtz")), *self.maybe("REPLACE")],
            lambda: ["KEYS", r.choice(["*", "s:*", "[sl]:?", "z:[^a]"])], lambda: ["DBSIZE"],
            lambda: ["SCAN", 0, "COUNT", 10000, *r.choice([[], ["TYPE", "hash"], ["MATCH", "z:*"]])],
            lambda: ["NOSUCHCOMMAND", "x"], lambda: ["GET"],
        ]
        return r.choice(choices)()

    def commands(self):
        """One command, or sometimes a transaction."""
        if self.rng.random() < 0.96:
            return [self.command()]
        watch = [["WATCH", self.typed(self.rng.choice("slhtz"))] for _ in range(self.rng.randint(0, 2))]
        # To Redis, an LTRIM that removes nothing is a change too.
        before = [c for c in self.many(self.command, 0, 2) if c[0] != "LTRIM"]
        inside = self.many(self.command, 0, 6)
        end = self.rng.choice([["EXEC"]] * 5 + [["DISCARD"], ["UNWATCH"]])
        return [*watch, *before, ["MULTI"], *inside, end, ["EXEC"]]


class Normaliser:
    """Turns replies into something that is equal if and only if they mean the same."""

    def __init__(self):
        self.queued = []

    def __call__(self, command, reply):
        name = command[0]
        if reply == "QUEUED":
            self.queued.append(command)
            return reply
        if name in ("EXEC", "DISCARD"):
            queued, self.queued = self.queued, []
            if isinstance(reply, list):
                return [self.normalise(c, r) for c, r in zip(queued, reply)]
        return self.normalise(command, reply)

    @staticmethod
    def normalise(command, reply):
        name = command[0]
        if isinstance(reply, ReplyError):
            text = str(reply)
            # Redis echoes the arguments of unknown commands; that detail is skipped.
            return ("error", text.split(",")[0] if text.startswith("ERR unknown command") else text)
        if name in TOLERANCE and reply is not None and reply >= 0:
            return Near(reply, TOLERANCE[name])
        if not isinstance(reply, list):
            return reply
        if name[0] in "BZ":
            reply = Normaliser.without_negative_zero(reply)
        if name.endswith("SCAN") and len(reply) == 2:
            items = reply[1]
            if name in ("HSCAN", "ZSCAN"):
                items = list(zip(items[::2], items[1::2]))
            return [reply[0], sorted(items)]
        if name == "HGETALL":
            return dict(zip(reply[::2], reply[1::2]))
        if name in UNORDERED or isinstance(reply, Set):
            return (type(reply).__name__, sorted(reply))
        return reply


    @staticmethod
    def without_negative_zero(reply):
        """Redis itself shows such a score as 0 or -0, depending on how it is stored."""
        if isinstance(reply, list):
            return type(reply)(map(Normaliser.without_negative_zero, reply))
        return b"0" if reply == b"-0" else reply


@unittest.skipUnless(shutil.which("redis-server"), "redis-server not installed")
class DifferentialTest(unittest.TestCase):
    def test_random_commands_with_resp2(self):
        self.compare(SEED, resp3=False)

    def test_random_commands_with_resp3(self):
        self.compare(SEED + 1, resp3=True)

    def compare(self, seed, resp3):
        generator = Generator(random.Random(seed))
        with Server("--appendonly", "yes") as mine, self.real() as redis, \
                mine.client(resp3=resp3) as a, redis.client(resp3=resp3) as b:
            read_a, read_b = Normaliser(), Normaliser()
            history, errors = [], 0
            while len(history) < STEPS // 2:
                batch = []
                while len(batch) < BATCH:
                    batch += generator.commands()
                for command, x, y in zip(batch, a.pipeline(batch), b.pipeline(batch)):
                    history.append(command)
                    x, y = read_a(command, x), read_b(command, y)
                    errors += isinstance(y, tuple) and y[0] == "error"
                    if x != y:
                        recent = "\n".join(str(c)[:300] for c in history[-15:])
                        self.fail(f"SEED={SEED}: after\n{recent}\nmini-redis: {x!r}\nredis:      {y!r}")
            print(f"seed {SEED}: {len(history)} commands compared, {errors} of them errors")

            # The log must rebuild the same dataset that the commands built.
            before = self.dump(a)
            self.assertEqual(self.dump(b), before)
            mine.kill()
            mine.start()
            with mine.client(resp3=resp3) as c:
                self.assertEqual(self.dump(c), before)

    @staticmethod
    def real():
        # Redis notices that a BLPOP has timed out only "hz" times per second.
        return Server("--save", "", "--appendonly", "no", "--hz", 500, command=[shutil.which("redis-server")])

    @staticmethod
    def dump(client):
        readers = {
            "string": ["GET"], "list": ["LRANGE", 0, -1], "hash": ["HGETALL"], "set": ["SMEMBERS"],
            "zset": ["ZRANGE", 0, -1, "WITHSCORES"],
        }
        out = {}
        for key in client.call("KEYS", "*"):
            kind = client.call("TYPE", key)
            command = [readers[kind][0], key, *readers[kind][1:]]
            out[key] = (Normaliser.normalise(command, client.call(*command)), client.call("TTL", key) >= 0)
        return out

    def test_commands_are_described_like_the_originals(self):
        """Clients read the number of arguments and the key positions from COMMAND."""
        with Server() as mine, self.real() as redis, mine.client() as a, redis.client() as b:
            names = sorted(a.call("COMMAND", "LIST"))
            self.assertEqual(len(names), a.call("COMMAND", "COUNT"))
            for x, y in zip(a.call("COMMAND", "INFO", *names), b.call("COMMAND", "INFO", *names)):
                self.assertEqual([x[0], x[1], x[3:6]], [y[0], y[1], y[3:6]])


if __name__ == "__main__":
    unittest.main()
