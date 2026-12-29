"""Sends the same random commands to mini-redis and to a real Redis server and
compares every reply. Skipped when redis-server is not installed.

SEED=123 STEPS=100000 python3 test_differential.py   # reproduce or go longer
"""

import os
import random
import shutil
import unittest

from harness import ReplyError, Server

SEED = int(os.environ.get("SEED", random.randrange(2**32)))
STEPS = int(os.environ.get("STEPS", 60_000))
BATCH = 200

# Replies whose order Redis leaves unspecified.
UNORDERED = {"KEYS", "SMEMBERS", "SINTER", "HKEYS", "HVALS"}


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

    def value(self):
        return self.rng.choice(["", "v", "hello world", "10", "-3", "a\r\nb", "x" * 100])

    def member(self):
        return f"m{self.rng.randrange(12)}"

    def score(self):
        return self.rng.choice([0, 1, 1, 2, 3, -1, 0.5, 2.25, "inf", "-inf", 1000000, "bad"])

    def bound(self):
        return self.rng.choice(["-inf", "+inf", "0", "1", "(1", "2.25", "(3", "-1", "(bad"])

    def many(self, make, low=1, high=4):
        return [make() for _ in range(self.rng.randint(low, high))]

    def pairs(self, a, b):
        return [x for _ in range(self.rng.randint(1, 3)) for x in (a(), b())]

    def maybe(self, *options):
        return [o for o in options if self.rng.random() < 0.25]

    def limit(self):
        if self.rng.random() < 0.6:
            return []
        return ["LIMIT", self.rng.choice([-1, 0, 1, 3]), self.rng.choice([-1, 0, 2, 100])]

    def command(self):
        r = self.rng
        s, l, h, t, z = (self.typed(p) for p in "slhtz")
        anything = self.typed(r.choice("slhtz"))
        choices = [
            lambda: ["SET", s, self.value(), *self.maybe("NX", "XX", "GET", "KEEPTTL")],
            lambda: ["SET", s, self.value(), r.choice(["EX", "PX"]), r.choice([1000, 5_000_000, 0, -1, "x"])],
            lambda: ["SETEX", s, r.choice([1000, 0]), self.value()],
            lambda: ["SETNX", s, self.value()],
            lambda: ["GET", s], lambda: ["GETDEL", s], lambda: ["GETSET", s, self.value()],
            lambda: ["MGET", *self.many(lambda: self.typed(r.choice("sl")))],
            lambda: ["MSET", *self.pairs(lambda: self.typed("s"), self.value)],
            lambda: ["APPEND", s, self.value()], lambda: ["STRLEN", s],
            lambda: ["GETRANGE", s, self.index(), self.index()],
            lambda: ["INCR", s], lambda: ["DECR", s],
            lambda: ["INCRBY", s, self.number()], lambda: ["DECRBY", s, self.number()],

            lambda: ["LPUSH", l, *self.many(self.value)], lambda: ["RPUSH", l, *self.many(self.value)],
            lambda: ["LPUSHX", l, self.value()], lambda: ["RPUSHX", l, self.value()],
            lambda: ["LPOP", l], lambda: ["RPOP", l],
            lambda: ["LPOP", l, r.choice([0, 1, 3, -1])], lambda: ["RPOP", l, r.choice([0, 2])],
            lambda: ["LLEN", l], lambda: ["LRANGE", l, self.index(), self.index()],
            lambda: ["LINDEX", l, self.index()], lambda: ["LSET", l, self.index(), self.value()],
            lambda: ["LTRIM", l, self.index(), self.index()],
            lambda: ["LREM", l, r.choice([-2, -1, 0, 1, 2]), self.value()],

            lambda: ["HSET", h, *self.pairs(self.member, self.value)],
            lambda: ["HSET", h, self.member()],
            lambda: ["HSETNX", h, self.member(), self.value()],
            lambda: ["HGET", h, self.member()], lambda: ["HMGET", h, *self.many(self.member)],
            lambda: ["HDEL", h, *self.many(self.member)], lambda: ["HGETALL", h],
            lambda: ["HKEYS", h], lambda: ["HVALS", h], lambda: ["HLEN", h],
            lambda: ["HEXISTS", h, self.member()], lambda: ["HINCRBY", h, self.member(), self.number()],

            lambda: ["SADD", t, *self.many(self.member)], lambda: ["SREM", t, *self.many(self.member)],
            lambda: ["SISMEMBER", t, self.member()], lambda: ["SCARD", t], lambda: ["SMEMBERS", t],
            lambda: ["SINTER", *self.many(lambda: self.typed("t"))],

            lambda: ["ZADD", z, *self.maybe("NX", "XX", "GT", "LT", "CH"), *self.pairs(self.score, self.member)],
            lambda: ["ZADD", z, *self.maybe("XX", "GT"), "INCR", self.score(), self.member()],
            lambda: ["ZINCRBY", z, self.score(), self.member()],
            lambda: ["ZREM", z, *self.many(self.member)], lambda: ["ZSCORE", z, self.member()],
            lambda: ["ZCARD", z], lambda: ["ZRANK", z, self.member()], lambda: ["ZREVRANK", z, self.member()],
            lambda: ["ZCOUNT", z, self.bound(), self.bound()],
            lambda: ["ZRANGE", z, self.index(), self.index(), *self.maybe("REV", "WITHSCORES")],
            lambda: ["ZRANGE", z, self.bound(), self.bound(), "BYSCORE", *self.maybe("REV", "WITHSCORES"),
                     *self.limit()],
            lambda: ["ZREVRANGE", z, self.index(), self.index(), *self.maybe("WITHSCORES")],
            lambda: ["ZRANGEBYSCORE", z, self.bound(), self.bound(), *self.maybe("WITHSCORES"), *self.limit()],
            lambda: ["ZREVRANGEBYSCORE", z, self.bound(), self.bound(), *self.limit()],
            lambda: ["ZREMRANGEBYSCORE", z, self.bound(), self.bound()],
            lambda: ["ZREMRANGEBYRANK", z, self.index(), self.index()],
            lambda: ["ZPOPMIN", z, *self.maybe(2)], lambda: ["ZPOPMAX", z, *self.maybe(2)],

            lambda: ["DEL", *self.many(lambda: self.typed(r.choice("slhtz")), 1, 2)],
            lambda: ["EXISTS", anything, anything], lambda: ["TYPE", anything],
            lambda: ["EXPIRE", anything, r.choice([1000, 90000, 0, -5, "x"]), *self.maybe("NX", "XX")],
            # GT and LT compare deadlines, so they need absolute ones: the two
            # servers do not run a relative EXPIRE in the same millisecond.
            lambda: ["PEXPIREAT", anything, r.choice([1, 9 * 10**13, 10**14]),
                     *self.maybe("NX", "XX", "GT", "LT")],
            lambda: ["TTL", anything], lambda: ["PERSIST", anything],
            lambda: ["RENAME", anything, self.typed(r.choice("slhtz"))],
            lambda: ["KEYS", r.choice(["*", "s:*", "[sl]:?", "z:[^a]"])], lambda: ["DBSIZE"],
            lambda: ["NOSUCHCOMMAND", "x"], lambda: ["GET"],
        ]
        return r.choice(choices)()


def normalise(command, reply):
    if isinstance(reply, ReplyError):
        text = str(reply)
        # Redis echoes the arguments of unknown commands; that detail is skipped.
        return ("error", text.split(",")[0] if text.startswith("ERR unknown command") else text)
    if command[0] in UNORDERED and isinstance(reply, list):
        return sorted(reply)
    if command[0] == "HGETALL" and isinstance(reply, list):
        return dict(zip(reply[::2], reply[1::2]))
    return reply


@unittest.skipUnless(shutil.which("redis-server"), "redis-server not installed")
class DifferentialTest(unittest.TestCase):
    def test_random_commands_get_identical_replies(self):
        real = [shutil.which("redis-server"), "--save", "", "--appendonly", "no"]
        rng = random.Random(SEED)
        generator = Generator(rng)
        with Server("--appendonly", "yes") as mine, Server(command=real) as redis:
            a, b = mine.client(), redis.client()
            history, errors = [], 0
            for _ in range(STEPS // BATCH):
                batch = [generator.command() for _ in range(BATCH)]
                for command, x, y in zip(batch, a.pipeline(batch), b.pipeline(batch)):
                    history.append(command)
                    x, y = normalise(command, x), normalise(command, y)
                    errors += isinstance(y, tuple)
                    if command[0] == "TTL" and x > 0 and y > 0:
                        # Same clock, but the deadlines were set some ms apart.
                        self.assertAlmostEqual(x, y, delta=1, msg=f"SEED={SEED}")
                    elif x != y:
                        recent = "\n".join(map(str, history[-15:]))
                        self.fail(f"SEED={SEED}: after\n{recent}\nmini-redis: {x!r}\nredis:      {y!r}")
            print(f"seed {SEED}: {len(history)} commands compared, {errors} of them errors")

            # The log must rebuild the same dataset that the commands built.
            before = self.dump(a)
            a.close()
            mine.kill()
            mine.start()
            with mine.client() as c:
                self.assertEqual(self.dump(c), before)
            self.assertEqual(self.dump(b), before)
            b.close()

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
            out[key] = (normalise(command, client.call(*command)), client.call("TTL", key) >= 0)
        return out


if __name__ == "__main__":
    unittest.main()
