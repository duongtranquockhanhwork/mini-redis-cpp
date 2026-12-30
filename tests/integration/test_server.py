"""Networking behaviour, seen from the outside."""

import os
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

from harness import BINARY, ReplyError, Server, encode, wait_until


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

    def test_blocked_client_gets_the_next_element(self):
        worker, producer = self.client(), self.client()
        # The PING has to wait too: replies come in the order of the requests.
        worker.sock.sendall(encode("BLPOP", "queue", 0) + encode("PING"))
        self.assertTrue(wait_until(lambda: producer.info("blocked_clients") == "1"))
        self.assertEqual(producer.call("RPUSH", "queue", "job"), 1)
        self.assertEqual(worker.read(), [b"queue", b"job"])
        self.assertEqual(worker.read(), "PONG")
        self.assertEqual(producer.call("LLEN", "queue"), 0)

    def test_blocked_client_that_leaves_takes_nothing_with_it(self):
        worker, producer = self.client(), self.client()
        worker.send("BLPOP", "queue", 0)
        self.assertTrue(wait_until(lambda: producer.info("blocked_clients") == "1"))
        worker.close()
        self.assertTrue(wait_until(lambda: producer.info("blocked_clients") == "0"))
        self.assertEqual(producer.call("RPUSH", "queue", "job"), 1)
        self.assertEqual(producer.call("LLEN", "queue"), 1)

    def test_blocking_timeout_is_exact(self):
        c = self.client()
        start = time.time()
        self.assertIsNone(c.call("BLPOP", "nothing", "0.25"))
        self.assertAlmostEqual(time.time() - start, 0.25, delta=0.1)

    def test_queue_with_many_workers_loses_nothing(self):
        producer = self.client()
        workers = [self.client() for _ in range(20)]
        for w in workers:
            w.sock.sendall(encode("BRPOP", "low", "high", 0) * 100)
        producer.pipeline([("LPUSH", ("low", "high")[i % 2], i) for i in range(2000)])
        jobs = [int(w.read()[1]) for w in workers for _ in range(100)]
        self.assertEqual(sorted(jobs), list(range(2000)))

    def test_optimistic_locking_between_connections(self):
        """Read, compute, write back. Only WATCH keeps the two from overwriting each other."""
        clients = [self.client(), self.client()]
        for c in clients:
            c.call("WATCH", "n")
        for c in clients:
            value = int(c.call("GET", "n") or 0)
            c.pipeline([("MULTI",), ("SET", "n", value + 1)])
        self.assertEqual(clients[0].call("EXEC"), ["OK"])
        self.assertIsNone(clients[1].call("EXEC"))

    def test_resp3(self):
        c = self.client(resp3=True)
        c.call("ZADD", "z", "1.5", "a")
        self.assertEqual(c.call("ZRANGE", "z", 0, -1, "WITHSCORES"), [[b"a", 1.5]])
        self.assertEqual(c.call("CONFIG", "GET", "databases"), {b"databases": b"1"})
        c.call("SUBSCRIBE", "news")
        self.assertEqual(c.call("PUBLISH", "news", "hi"), 1)  # allowed while subscribed
        self.assertEqual(c.read(), [b"message", b"news", b"hi"])

    def test_managing_clients(self):
        admin, victim, waiting = self.client(), self.client(), self.client()
        victim.call("CLIENT", "SETNAME", "victim")
        number = waiting.call("CLIENT", "ID")
        waiting.send("BLPOP", "nothing", 0)
        self.assertTrue(wait_until(lambda: admin.info("blocked_clients") == "1"))

        lines = [dict(f.split("=", 1) for f in line.split()) for line in
                 admin.call("CLIENT", "LIST").decode().splitlines()]
        by_id = {int(line["id"]): line for line in lines}
        self.assertEqual((by_id[number]["flags"], by_id[number]["cmd"]), ("b", "blpop"))
        [named] = [line for line in lines if line["name"] == "victim"]

        self.assertEqual(admin.call("CLIENT", "UNBLOCK", number), 1)
        self.assertIsNone(waiting.read())
        self.assertEqual(admin.call("CLIENT", "KILL", "ADDR", named["addr"]), 1)
        with self.assertRaises(ConnectionError):
            victim.read()

    def test_monitor_shows_commands_but_no_passwords(self):
        c, monitor = self.client(), self.client()
        monitor.call("MONITOR")
        with self.assertRaises(ReplyError):
            c.call("AUTH", "typed-by-mistake")
        c.call("SET", "k", 'a "quoted"\n\x00')
        self.assertRegex(monitor.read(), r'^\d+\.\d{6} \[0 127\.0\.0\.1:\d+\] "SET" "k" "a \\"quoted\\"\\n\\x00"$')

    def test_slow_commands_are_remembered(self):
        c = self.client()
        c.call("SLOWLOG", "RESET")
        c.call("CONFIG", "SET", "slowlog-log-slower-than", 0, "slowlog-max-len", 2)
        c.call("SET", "k", "x" * 1000)
        [newest, *rest] = c.call("SLOWLOG", "GET")
        self.assertEqual(newest[3], [b"SET", b"k", b"x" * 128 + b"... (872 more bytes)"])
        self.assertLessEqual(len(rest), 1)

    def test_info_sections_and_statistics(self):
        c = self.client()
        c.pipeline([("GET", "k")] * 10)
        text = c.call("INFO", "commandstats").decode()
        self.assertRegex(text, r"^# Commandstats\r\n(cmdstat_\w+:.*\r\n)*cmdstat_get:calls=10,usec=\d+,usec_per_call=")
        self.assertNotIn("# Server", text)
        self.assertEqual(c.info("keyspace_misses"), "10")
        c.call("CONFIG", "RESETSTAT")
        self.assertEqual(c.info("keyspace_misses"), "0")
        self.assertEqual(int(c.info("connected_clients")), 1)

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


class StartupTest(unittest.TestCase):
    def test_config_file(self):
        with tempfile.NamedTemporaryFile("w", suffix=".conf") as file:
            file.write('# comment\n\nmaxmemory   64mb\nrequirepass "two words"\n')
            file.flush()
            binary = os.path.abspath(BINARY)
            with Server("--maxmemory", "32mb", command=[binary, file.name]) as server, server.client() as c:
                with self.assertRaisesRegex(ReplyError, "^NOAUTH"):
                    c.call("CONFIG", "GET", "maxmemory")
                c.call("AUTH", "two words")
                # Options on the command line win.
                self.assertEqual(c.call("CONFIG", "GET", "maxmemory"), [b"maxmemory", b"33554432"])
            file.write("maxmemmory 1\n")
            file.flush()
            failed = subprocess.run([binary, file.name], capture_output=True, text=True, timeout=20)
            self.assertEqual(failed.returncode, 2)
            self.assertIn("line 5: bad option: maxmemmory 1", failed.stderr)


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
