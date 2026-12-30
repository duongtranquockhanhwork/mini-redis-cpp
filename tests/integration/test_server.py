"""Networking behaviour, seen from the outside."""

import os
import shutil
import socket
import subprocess
import time
import unittest

from harness import ReplyError, Server, encode, wait_until


class ServerTest(unittest.TestCase):
    options = ()

    def setUp(self):
        self.server = Server(*self.options)
        self.addCleanup(self.server.__exit__)

    def client(self, **kwargs):
        c = self.server.client(**kwargs)
        self.addCleanup(c.close)
        return c

    def test_request_split_into_single_bytes(self):
        c = self.client()
        for byte in encode("SET", "key", "value") + encode("GET", "key"):
            c.sock.sendall(bytes([byte]))
        self.assertEqual(c.read(), "OK")
        self.assertEqual(c.read(), b"value")

    def test_pipeline_keeps_order(self):
        c = self.client()
        replies = c.pipeline([("INCR", "n")] * 50_000)
        self.assertEqual(replies, list(range(1, 50_001)))

    def test_large_binary_value(self):
        c = self.client()
        value = os.urandom(20 * 1024 * 1024)
        c.call("SET", "big", value)
        self.assertEqual(c.call("GET", "big"), value)

    def test_inline_commands(self):
        c = self.client()
        c.sock.sendall(b"SET greeting hi\r\nGET greeting\n")
        self.assertEqual(c.read(), "OK")
        self.assertEqual(c.read(), b"hi")

    def test_protocol_error_is_reported_and_closes(self):
        c = self.client()
        c.sock.sendall(encode("PING") + b"*1\r\n:oops\r\n" + encode("SET", "never", "run"))
        self.assertEqual(c.read(), "PONG")
        self.assertIsInstance(c.read(), ReplyError)
        with self.assertRaises(ConnectionError):
            c.read()
        self.assertEqual(self.client().call("EXISTS", "never"), 0)

    def test_web_page_cannot_run_commands(self):
        """What a browser sends when a page does fetch("http://127.0.0.1:6379", {method: "POST", body})."""
        self.client().call("SET", "k", "v")
        for body in (b"FLUSHALL\r\n", encode("FLUSHALL")):
            c = self.client()
            c.sock.sendall(b"POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
            self.assertIn("not an HTTP server", str(c.read()))
            with self.assertRaises(ConnectionError):
                c.read()
        self.assertEqual(self.client().call("GET", "k"), b"v")

    def test_replies_arrive_after_client_stops_sending(self):
        c = self.client()
        c.sock.sendall(encode("PING") * 1000)
        c.sock.shutdown(socket.SHUT_WR)
        self.assertEqual([c.read() for _ in range(1000)], ["PONG"] * 1000)
        self.assertEqual(c.file.read(), b"")

    def test_quit(self):
        c = self.client()
        self.assertEqual(c.call("QUIT"), "OK")
        self.assertEqual(c.file.read(), b"")

    def test_client_that_does_not_read_cannot_exhaust_memory(self):
        """1000 x 1 MB of replies are requested; the server must stop after a few."""
        self.client().call("SET", "blob", b"x" * 1024 * 1024)
        greedy = self.client(timeout=60)
        greedy.sock.sendall(encode("GET", "blob") * 1000)
        time.sleep(0.5)
        other = self.client()
        self.assertEqual(other.call("PING"), "PONG")
        self.assertLess(int(other.info("used_memory")), 20 * 1024 * 1024)
        # Nothing was dropped: once the client reads, it gets all of it.
        for _ in range(1000):
            self.assertEqual(len(greedy.read()), 1024 * 1024)

    def test_slow_subscriber_is_disconnected(self):
        slow = self.client()
        slow.call("SUBSCRIBE", "news")
        publisher = self.client()
        message = b"x" * 1024 * 1024
        self.assertTrue(wait_until(lambda: publisher.call("PUBLISH", "news", message) == 0))
        self.assertEqual(publisher.call("PING"), "PONG")
        self.assertTrue(wait_until(lambda: publisher.info("connected_clients") == "1"))

    def test_pubsub_between_connections(self):
        subscriber, publisher = self.client(), self.client()
        self.assertEqual(subscriber.call("SUBSCRIBE", "a"), [b"subscribe", b"a", 1])
        self.assertEqual(subscriber.call("PSUBSCRIBE", "a*"), [b"psubscribe", b"a*", 2])
        self.assertEqual(publisher.call("PUBLISH", "a", "hi"), 2)
        self.assertEqual(subscriber.read(), [b"message", b"a", b"hi"])
        self.assertEqual(subscriber.read(), [b"pmessage", b"a*", b"a", b"hi"])
        with self.assertRaises(ReplyError):
            subscriber.call("GET", "x")
        subscriber.call("UNSUBSCRIBE")
        self.assertEqual(subscriber.call("PUNSUBSCRIBE"), [b"punsubscribe", b"a*", 0])
        self.assertIsNone(subscriber.call("GET", "x"))
        subscriber.call("SUBSCRIBE", "a")
        subscriber.close()
        self.assertTrue(wait_until(lambda: publisher.call("PUBLISH", "a", "hi") == 0))

    def test_many_clients(self):
        clients = [self.client() for _ in range(500)]
        for c in clients:
            c.send("INCR", "n")
        self.assertEqual(sorted(c.read() for c in clients), list(range(1, 501)))

    def test_keys_expire_without_being_read(self):
        c = self.client()
        c.pipeline([("SET", f"k{i}", "v", "PX", 100) for i in range(5000)])
        self.assertTrue(wait_until(lambda: c.call("DBSIZE") == 0, timeout=5))
        self.assertEqual(c.info("expired_keys"), "5000")

    def test_idle_server_uses_no_cpu(self):
        self.client().call("SET", "k", "v", "EX", 1000)

        def cpu_ticks():
            with open(f"/proc/{self.server.process.pid}/stat") as f:
                fields = f.read().rsplit(")", 1)[1].split()
            return int(fields[11]) + int(fields[12])

        before = cpu_ticks()
        time.sleep(1)
        self.assertLessEqual(cpu_ticks() - before, 1)

    def test_sigterm_exits_cleanly(self):
        self.assertEqual(self.server.terminate(), 0)

    @unittest.skipUnless(shutil.which("redis-cli"), "redis-cli not installed")
    def test_real_redis_cli(self):
        def cli(*args):
            return subprocess.run(["redis-cli", "-p", str(self.server.port), *args],
                                  capture_output=True, text=True, timeout=20, check=True).stdout.strip()

        self.assertEqual(cli("ZADD", "board", "3", "an", "1", "binh"), "2")
        self.assertEqual(cli("ZRANGE", "board", "0", "-1").split(), ["binh", "an"])
        for i in range(500):
            self.client().call("SET", f"scan:{i}", i) if i % 100 == 0 else None
        self.assertEqual(len(cli("--scan", "--pattern", "scan:*").split()), 5)


class MaxClientsTest(unittest.TestCase):
    def test_extra_client_is_refused(self):
        with Server("--maxclients", 2) as server:
            with server.client() as a:
                # The startup probe may still be connected for a moment.
                self.assertTrue(wait_until(lambda: a.info("connected_clients") == "1"))
                with server.client() as b, server.client() as extra:
                    self.assertEqual(b.call("PING"), "PONG")
                    self.assertIn("max number of clients", str(extra.read()))


class MaxMemoryTest(unittest.TestCase):
    def test_stays_under_the_limit(self):
        with Server("--maxmemory", "20mb", "--maxmemory-policy", "allkeys-lru") as server:
            with server.client() as c:
                for batch in range(50):
                    replies = c.pipeline([("SET", f"k{batch}:{i}", "x" * 1000) for i in range(1000)])
                    self.assertEqual(set(replies), {"OK"})
                self.assertLess(int(c.info("used_memory")), 21 * 1024 * 1024)
                self.assertGreater(int(c.info("evicted_keys")), 25_000)

    def test_lowering_the_limit_does_not_freeze_the_server(self):
        with Server("--maxmemory-policy", "allkeys-lru") as server:
            with server.client() as c:
                for batch in range(60):
                    c.pipeline([("SET", f"k{batch}:{i}", i) for i in range(5000)])
                c.call("CONFIG", "SET", "maxmemory", "1mb")
                slowest = 0
                while int(c.info("used_memory")) > 1024 * 1024:
                    start = time.time()
                    c.call("SET", "k", "v")
                    slowest = max(slowest, time.time() - start)
                self.assertLess(slowest, 0.1)  # evicting everything at once takes several times longer


if __name__ == "__main__":
    unittest.main()
