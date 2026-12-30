"""Kills the server at bad moments and checks what is left."""

import os
import random
import resource
import subprocess
import time
import unittest

from harness import ReplyError, Server, encode, free_port, wait_until


class PersistenceTest(unittest.TestCase):
    def check_acknowledged_writes_survive_kill(self, policy, rewrite):
        """SIGKILL while a client is writing. Every acknowledged INCR must be there.

        At most one more may be: executed and logged, but killed before the reply.
        """
        with Server("--appendonly", "yes", "--appendfsync", policy) as server:
            acknowledged = 0
            for round_number in range(8):
                client = server.client()
                stop_at = time.time() + random.uniform(0.02, 0.25)
                while time.time() < stop_at:
                    client.send("INCR", "n")
                    acknowledged = client.read()
                    if rewrite and acknowledged % 50 == 0:
                        client.send("BGREWRITEAOF")
                        client.read()
                client.send("INCR", "n")
                server.kill()
                client.close()
                server.start()
                with server.client() as c:
                    recovered = int(c.call("GET", "n"))
                self.assertIn(recovered, (acknowledged, acknowledged + 1), f"round {round_number}")
                acknowledged = recovered
            self.assertGreater(acknowledged, 50)

    def test_kill_never_splits_a_transaction(self):
        """Money moves between two accounts. Whatever happens, none may appear or vanish."""
        with Server("--appendonly", "yes") as server:
            with server.client() as c:
                c.call("MSET", "a", 1000, "b", 1000)
            for _ in range(8):
                client = server.client()
                transfer = [("MULTI",), ("DECRBY", "a", 7), ("LPUSH", "log", "a to b"), ("INCRBY", "b", 7), ("EXEC",)]
                stop_at = time.time() + random.uniform(0.02, 0.1)
                while time.time() < stop_at:
                    client.pipeline(transfer * 20)
                client.sock.sendall(b"".join(encode(*command) for command in transfer * 200))
                server.kill()
                client.close()
                server.start()
                with server.client() as c:
                    a, b = map(int, c.call("MGET", "a", "b"))
                    self.assertEqual(a + b, 2000)
                    self.assertEqual(c.call("LLEN", "log") * 7, b - 1000)

    def test_kill_with_fsync_always(self):
        self.check_acknowledged_writes_survive_kill("always", rewrite=False)

    def test_kill_with_fsync_everysec(self):
        self.check_acknowledged_writes_survive_kill("everysec", rewrite=False)

    def test_kill_during_rewrites(self):
        self.check_acknowledged_writes_survive_kill("everysec", rewrite=True)

    def test_clean_shutdown_and_restart(self):
        with Server("--appendonly", "yes", "--appendfsync", "no") as server:
            with server.client() as c:
                c.pipeline([("SET", f"k{i}", i) for i in range(10_000)])
            self.assertEqual(server.terminate(), 0)
            server.start()
            with server.client() as c:
                self.assertEqual(c.call("DBSIZE"), 10_000)
                self.assertEqual(c.call("GET", "k9999"), b"9999")

    def test_automatic_rewrite(self):
        with Server("--appendonly", "yes", "--auto-aof-rewrite-min-size", "1mb") as server:
            with server.client() as c:
                for _ in range(40):
                    c.pipeline([("SET", "same", "x" * 100)] * 1000)
                self.assertTrue(wait_until(lambda: int(c.info("aof_rewrites")) >= 1))
                self.assertTrue(wait_until(lambda: c.info("aof_rewrite_in_progress") == "0"))
            self.assertLess(os.path.getsize(server.aof), 4 * 1024 * 1024)

    def test_disk_full(self):
        """The file cannot grow past 64 KB: a stand-in for a full disk."""
        with Server("--appendonly", "yes", file_limit=64 * 1024) as server:
            with server.client() as c:
                error = None
                for i in range(200):
                    c.send("SET", f"k{i}", "x" * 1000)
                    reply = c.read()
                    if isinstance(reply, ReplyError):
                        error = str(reply)
                        break
                self.assertIn("MISCONF", error or "")
                self.assertEqual(c.call("GET", "k0"), b"x" * 1000)  # reads still work

                # Space comes back: the server recovers on its own.
                hard = resource.getrlimit(resource.RLIMIT_FSIZE)[1]
                resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, (hard, hard))
                self.assertTrue(wait_until(lambda: c.info("aof_last_write_status") == "ok"))
                c.call("SET", "after", "recovery")
                size = c.call("DBSIZE")
            server.file_limit = None
            server.kill()
            server.start()
            with server.client() as c:
                self.assertEqual(c.call("DBSIZE"), size)

    def test_damaged_file_stops_startup(self):
        with Server("--appendonly", "yes") as server:
            with server.client() as c:
                c.pipeline([("SET", f"k{i}", i) for i in range(100)])
            server.terminate()
            with open(server.aof, "r+b") as f:
                f.seek(500)
                f.write(b"\0" * 20)
            server.spawn()
            self.assertEqual(server.process.wait(timeout=20), 1)
            self.assertIn("damaged", server.log())

    def test_second_server_on_same_port_leaves_the_file_alone(self):
        with Server("--appendonly", "yes") as server:
            with server.client() as c:
                c.call("SET", "k", "v")
            second = subprocess.run([*server.command, "--port", str(server.port), "--appendonly", "yes"],
                                    cwd=server.dir, capture_output=True, text=True, timeout=20)
            self.assertEqual(second.returncode, 1)
            self.assertIn("Address already in use", second.stderr)
            with server.client() as c:
                self.assertEqual(c.call("GET", "k"), b"v")

    def test_second_server_on_same_file_is_refused(self):
        with Server("--appendonly", "yes") as server:
            with server.client() as c:
                c.call("SET", "k", "v")
                for _ in range(2):  # the second time the file is a fresh one from a rewrite
                    second = subprocess.run([*server.command, "--port", str(free_port()), "--appendonly", "yes"],
                                            cwd=server.dir, capture_output=True, text=True, timeout=20)
                    self.assertEqual(second.returncode, 1)
                    self.assertIn("in use by another server", second.stderr)
                    c.call("BGREWRITEAOF")
                    self.assertTrue(wait_until(lambda: c.info("aof_rewrite_in_progress") == "0"))
                self.assertEqual(c.info("aof_rewrites"), "2")
            server.kill()
            server.start()  # the lock died with its owner

    def test_clients_may_leave_while_a_rewrite_begins(self):
        """The forked child starts with copies of all sockets, so for epoll a closed one lives on."""
        with Server("--appendonly", "yes") as server, server.client() as c:
            c.pipeline([("SET", f"k{i}", "x" * 100) for i in range(20000)])
            for _ in range(60):
                others = [server.client() for _ in range(20)]
                for other in others:
                    other.call("PING")
                c.send("BGREWRITEAOF")
                for other in others:
                    other.close()
                c.read()
                self.assertTrue(wait_until(lambda: c.info("aof_rewrite_in_progress") == "0"))
            self.assertEqual(c.info("connected_clients"), "1")


if __name__ == "__main__":
    unittest.main()
