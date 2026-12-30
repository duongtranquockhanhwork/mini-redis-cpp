"""One server as a copy of another: full copies, broken connections, promotion."""

import random
import re
import select
import socket
import threading
import time
import unittest

from harness import Client, ReplyError, Server, free_port, wait_until


class Proxy:
    """Stands between a replica and its primary and can cut the connection."""

    def __init__(self, target):
        self.target = target
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.open = True
        self.budget = None  # bytes to let through before cutting
        self.pair = None
        self.closed = False
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while not self.closed:
            try:
                near, _ = self.listener.accept()
            except OSError:
                return
            if not self.open:
                near.close()
                continue
            far = socket.create_connection(("127.0.0.1", self.target))
            self.pair = (near, far)
            self.relay(near, far)
            near.close()
            far.close()

    def relay(self, near, far):
        other = {near: far, far: near}
        while True:
            try:
                for source in select.select([near, far], [], [], 0.05)[0]:
                    data = source.recv(16384)
                    if not data:
                        return
                    if source is far and self.budget is not None:
                        data = data[: self.budget]
                        self.budget -= len(data)
                    other[source].sendall(data)
                    if self.budget == 0:
                        self.budget = None
                        return
                if not self.open:
                    return
            except OSError:
                return

    def close(self):
        self.closed = True
        self.open = False
        self.listener.close()


def dump(client):
    readers = {
        "string": ["GET"], "list": ["LRANGE", 0, -1], "hash": ["HGETALL"], "set": ["SMEMBERS"],
        "zset": ["ZRANGE", 0, -1, "WITHSCORES"],
    }
    out = {}
    for key in sorted(client.call("KEYS", "*")):
        kind = client.call("TYPE", key)
        if kind == "none":
            continue  # has just expired
        value = client.call(readers[kind][0], key, *readers[kind][1:])
        if kind == "hash":
            value = dict(zip(value[::2], value[1::2]))
        out[key] = (sorted(value) if kind == "set" else value, client.call("PEXPIRETIME", key))
    return out


def offset(client):
    return int(client.info("master_repl_offset"))


class ReplicationTest(unittest.TestCase):
    def follow(self, replica, port):
        self.assertEqual(replica.call("REPLICAOF", "127.0.0.1", port), "OK")

    def assert_in_sync(self, primary, *replicas):
        for replica in replicas:
            self.assertTrue(
                wait_until(lambda: replica.info("master_link_status") == "up" and
                           offset(replica) == offset(primary)),
                "the replica does not catch up")
            # Keys expire all the time, also between the two dumps.
            if not wait_until(lambda: dump(replica) == dump(primary), timeout=3):
                self.assertEqual(dump(replica), dump(primary))

    @staticmethod
    def write(client, rng, count):
        """Changes of every kind, including ones that depend on the time or on chance."""
        kinds = [
            lambda k, v: ("SET", "s" + k, v), lambda k, v: ("SET", "s" + k, v, "PX", rng.randint(1, 100000)),
            lambda k, v: ("INCR", "n" + k), lambda k, v: ("RPUSH", "l" + k, v, v),
            lambda k, v: ("LPOP", "l" + k), lambda k, v: ("HSET", "h" + k, v, k),
            lambda k, v: ("HINCRBYFLOAT", "hf" + k, "x", "0.1"), lambda k, v: ("SADD", "t" + k, v, k),
            lambda k, v: ("SPOP", "t" + k), lambda k, v: ("ZADD", "z" + k, rng.random(), v),
            lambda k, v: ("ZPOPMIN", "z" + k), lambda k, v: ("EXPIRE", "h" + k, rng.randint(1, 100)),
            lambda k, v: ("DEL", "s" + k), lambda k, v: ("RENAME", "s" + k, "s" + v),
        ]
        batch = []
        for _ in range(count):
            command = rng.choice(kinds)(str(rng.randrange(40)), str(rng.randrange(1000)))
            if rng.random() < 0.1:
                batch += [("MULTI",), command, ("INCR", "transactions"), ("EXEC",)]
            else:
                batch.append(command)
        client.pipeline(batch)

    def test_copies_the_dataset_and_follows(self):
        rng = random.Random(1)
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            self.write(primary, rng, 3000)
            replica.call("SET", "of-its-own", 1)
            self.follow(replica, a.port)
            self.write(primary, rng, 3000)
            self.assert_in_sync(primary, replica)
            self.write(primary, rng, 3000)
            self.assert_in_sync(primary, replica)
            self.assertIsNone(replica.call("GET", "of-its-own"))

            self.assertEqual(primary.info("connected_slaves"), "1")
            self.assertRegex(primary.info("slave0"), rf"ip=127.0.0.1,port={b.port},state=online,offset=\d+,lag=\d")
            self.assertEqual(primary.call("ROLE")[0], b"master")
            self.assertEqual(replica.call("ROLE")[:4], [b"slave", b"127.0.0.1", a.port, b"connected"])
            self.assertEqual(replica.info("role"), "slave")
            self.assertTrue(wait_until(lambda: primary.call("ROLE")[2][0][2].decode() == str(offset(primary))))

    def test_several_replicas_share_one_snapshot(self):
        with Server() as a, Server("--replicaof", "127.0.0.1", a.port) as b, \
                Server("--replicaof", f"127.0.0.1 {a.port}") as c, \
                a.client() as primary, b.client() as first, c.client() as second:
            primary.call("SET", "k", "v")
            self.assert_in_sync(primary, first, second)

    def test_large_copy_while_writing(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            value = "x" * 1000
            primary.pipeline([("SET", f"big{i}", value + str(i)) for i in range(60000)])
            self.follow(replica, a.port)
            answered = refused = 0
            while replica.info("master_link_status") != "up":
                primary.call("INCR", "during")
                try:
                    replica.call("GET", "during")
                    answered += 1
                except ReplyError as e:
                    self.assertTrue(str(e).startswith("LOADING"), e)
                    refused += 1
            self.assertGreater(refused, 0)
            self.assertTrue(wait_until(lambda: offset(replica) == offset(primary)))
            self.assertEqual(replica.call("DBSIZE"), 60001)
            self.assertEqual(replica.call("GET", "big59999"), (value + "59999").encode())
            self.assertEqual(replica.call("GET", "during"), primary.call("GET", "during"))

    def test_continues_after_a_broken_connection(self):
        rng = random.Random(2)
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            proxy = Proxy(a.port)
            self.addCleanup(proxy.close)
            self.follow(replica, proxy.port)
            self.write(primary, rng, 500)
            self.assert_in_sync(primary, replica)
            for _ in range(4):
                # Cut at an arbitrary byte, often in the middle of a transaction.
                proxy.budget = rng.randrange(1, 20000)
                self.write(primary, rng, 1000)
                self.assert_in_sync(primary, replica)
            self.assertEqual(b.log().count("copying the whole dataset"), 1)
            self.assertGreaterEqual(b.log().count("continuing where"), 3)

    def test_copies_again_after_missing_too_much(self):
        with Server("--repl-backlog-size", "10kb") as a, Server() as b, \
                a.client() as primary, b.client() as replica:
            proxy = Proxy(a.port)
            self.addCleanup(proxy.close)
            self.follow(replica, proxy.port)
            self.assert_in_sync(primary, replica)
            proxy.open = False
            self.assertTrue(wait_until(lambda: replica.info("master_link_status") == "down"))
            primary.pipeline([("SET", f"k{i}", "x" * 100) for i in range(1000)])
            self.assertEqual(replica.call("GET", "k1"), None)  # old data is better than none
            proxy.open = True
            self.assert_in_sync(primary, replica)
            self.assertEqual(b.log().count("copying the whole dataset"), 2)

    def test_connection_broken_during_the_copy(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            primary.pipeline([("SET", f"k{i}", "x" * 1000) for i in range(3000)])
            proxy = Proxy(a.port)
            self.addCleanup(proxy.close)
            proxy.budget = 1_000_000
            self.follow(replica, proxy.port)
            self.assertTrue(wait_until(lambda: "lost the primary" in b.log()))
            self.assertRaisesRegex(ReplyError, "LOADING", replica.call, "GET", "k1")
            self.assert_in_sync(primary, replica)

    def test_replica_is_read_only(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            blocked = b.client()
            blocked.send("BLPOP", "queue", 0)
            self.assertTrue(wait_until(lambda: replica.info("blocked_clients") == "1"))
            self.follow(replica, a.port)
            self.assertIn("UNBLOCKED", str(blocked.read()))
            blocked.close()
            self.assert_in_sync(primary, replica)
            self.assertRaisesRegex(ReplyError, "READONLY", replica.call, "SET", "k", "v")
            replica.call("MULTI")
            self.assertRaisesRegex(ReplyError, "READONLY", replica.call, "SET", "k", "v")
            self.assertRaisesRegex(ReplyError, "EXECABORT", replica.call, "EXEC")

    def test_slow_replica_is_kept(self):
        """What a replica has not read yet waits in memory. Meanwhile it still counts as alive."""
        with Server() as a, a.client() as primary, a.client() as raw:
            raw.send("PSYNC", "?", 0)
            self.assertTrue(wait_until(lambda: "slave0" in primary.call("INFO").decode() and
                                       "online" in primary.info("slave0")))
            for _ in range(20):
                primary.call("SET", "k", "x" * 1_000_000)
            raw.send("REPLCONF", "ACK", 12345)
            self.assertTrue(wait_until(lambda: "offset=12345" in primary.info("slave0")))
            self.assertRegex(raw.read(), r"FULLRESYNC [0-9a-f]{40} 0")
            line = raw.file.readline()
            while line == b"\n":  # "still preparing"
                line = raw.file.readline()
            self.assertEqual(line, b"$0\r\n")
            received = 0
            while received < 20:
                command = raw.read()
                if command != [b"PING"]:
                    self.assertEqual(command[:2], [b"SET", b"k"])
                    received += 1
            raw.send("GET", "k")
            self.assertIn("can't interact", str(raw.read()))

    def test_expired_keys_go_when_the_primary_says_so(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            self.follow(replica, a.port)
            primary.call("SET", "short", "v", "PX", 300)
            self.assert_in_sync(primary, replica)
            self.assertEqual(replica.call("GET", "short"), b"v")
            time.sleep(0.4)
            self.assertIsNone(replica.call("GET", "short"))
            self.assertTrue(wait_until(lambda: replica.call("DBSIZE") == 0))
            self.assert_in_sync(primary, replica)

    def test_published_messages_reach_subscribers_of_the_replica(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica, \
                b.client() as subscriber:
            self.follow(replica, a.port)
            self.assert_in_sync(primary, replica)
            subscriber.call("SUBSCRIBE", "news")
            primary.call("PUBLISH", "news", "hello")
            self.assertEqual(subscriber.read(), [b"message", b"news", b"hello"])

    def test_watch_notices_changes_from_the_primary(self):
        with Server() as a, Server() as b, a.client() as primary, b.client() as replica:
            self.follow(replica, a.port)
            self.assert_in_sync(primary, replica)
            replica.call("WATCH", "k")
            primary.call("SET", "k", 1)
            self.assertTrue(wait_until(lambda: offset(replica) == offset(primary)))
            replica.pipeline([("MULTI",), ("GET", "k")])
            self.assertIsNone(replica.call("EXEC"))

    def test_promotion_lets_the_others_continue(self):
        """a <- b, a <- c. a dies, b takes over, and c follows b without a new copy."""
        rng = random.Random(3)
        with Server() as a, Server() as b, Server() as c, \
                a.client() as old, b.client() as new, c.client() as other:
            self.follow(new, a.port)
            self.follow(other, a.port)
            self.write(old, rng, 1000)
            self.assert_in_sync(old, new, other)
            a.kill()
            self.assertEqual(new.call("REPLICAOF", "NO", "ONE"), "OK")
            new.call("SET", "after", "promotion")
            self.assertNotEqual(new.info("master_replid2"), "0" * 40)
            self.follow(other, b.port)
            self.assert_in_sync(new, other)
            self.assertEqual(c.log().count("copying the whole dataset"), 1)

    def test_replica_of_a_replica(self):
        rng = random.Random(4)
        with Server() as a, Server() as b, Server() as c, \
                a.client() as first, b.client() as second, c.client() as third:
            self.follow(third, b.port)
            self.follow(second, a.port)
            self.write(first, rng, 2000)
            self.assert_in_sync(first, second, third)
            self.write(first, rng, 2000)
            self.assert_in_sync(first, second, third)

    def test_changing_the_primary_repeatedly(self):
        with Server() as a, Server() as b, Server() as c, \
                a.client() as first, b.client() as second, c.client() as replica:
            first.call("SET", "from", "a")
            second.call("SET", "from", "b")
            for _ in range(10):
                self.follow(replica, a.port)
                self.follow(replica, b.port)
                replica.call("REPLICAOF", "NO", "ONE")
                self.follow(replica, a.port)
                self.follow(replica, b.port)
            self.assert_in_sync(second, replica)
            self.follow(replica, a.port)
            self.assertTrue(wait_until(lambda: replica.info("master_port") == str(a.port)))
            self.assert_in_sync(first, replica)

    def test_replica_with_its_own_file_survives_a_restart(self):
        rng = random.Random(5)
        with Server("--appendonly", "yes") as a, Server("--appendonly", "yes") as b:
            with a.client() as primary, b.client() as replica:
                proxy = Proxy(a.port)
                self.addCleanup(proxy.close)
                self.follow(replica, proxy.port)
                self.write(primary, rng, 1000)
                self.assert_in_sync(primary, replica)
                proxy.budget = 5000  # a broken transaction must not reach the file
                self.write(primary, rng, 2000)
                self.assert_in_sync(primary, replica)
                expected = dump(primary)
            self.assertEqual(b.terminate(), 0)
            b.start()
            with b.client() as replica:
                self.assertEqual(dump(replica).keys() - expected.keys(), set())
                self.assertEqual({k: v for k, v in dump(replica).items()}, {
                    k: v for k, v in expected.items() if v[1] < 0 or v[1] > time.time() * 1000})

    def test_password(self):
        with Server("--requirepass", "secret") as a, Server("--masterauth", "secret") as b, Server() as c, \
                a.client() as primary, b.client() as replica, c.client() as stranger:
            primary.call("AUTH", "secret")
            primary.call("SET", "k", "v")
            self.follow(replica, a.port)
            self.follow(stranger, a.port)
            self.assert_in_sync(primary, replica)
            self.assertTrue(wait_until(lambda: "NOAUTH" in c.log()))
            self.assertEqual(stranger.info("master_link_status"), "down")

    def test_primary_that_does_not_answer(self):
        with Server() as b, b.client() as replica:
            replica.call("SET", "k", "v")
            self.follow(replica, free_port())
            time.sleep(0.3)
            self.assertEqual(replica.info("master_link_status"), "down")
            self.assertEqual(replica.call("GET", "k"), b"v")
            self.assertRaisesRegex(ReplyError, "Invalid master port", replica.call, "REPLICAOF", "localhost", "x")

    def test_primary_that_talks_nonsense(self):
        for nonsense in [b"HTTP/1.1 400 Bad Request\r\n\r\n", b"+OK\r\n+FULLRESYNC x\r\n",
                         b"+OK\r\n+FULLRESYNC abc 5\r\n$-7\r\n", b"+OK\r\n+FULLRESYNC abc 5\r\n$3\r\nabc",
                         b"+OK\r\n+FULLRESYNC abc 5\r\n$14\r\n*1\r\n$4\r\nNOPE\r\n",
                         b"+OK\r\n+FULLRESYNC abc 5\r\n$5\r\n*1\r\n$"]:
            with self.subTest(nonsense), socket.create_server(("127.0.0.1", 0)) as liar, \
                    Server() as b, b.client() as replica:
                self.follow(replica, liar.getsockname()[1])
                connection, _ = liar.accept()
                connection.sendall(nonsense)
                self.assertTrue(wait_until(lambda: "lost the primary" in b.log()), b.log())
                self.assertEqual(replica.call("PING"), "PONG")
                connection.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
