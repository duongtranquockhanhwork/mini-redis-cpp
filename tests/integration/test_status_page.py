"""The page for browsers, on the same port as the Redis protocol."""

import http.client
import json
import socket
import unittest

from harness import Server, wait_until


class StatusPageTest(unittest.TestCase):
    def get(self, server, path="/", method="GET", **headers):
        connection = http.client.HTTPConnection("127.0.0.1", server.port, timeout=20)
        self.addCleanup(connection.close)
        connection.request(method, path, headers={"Host": f"localhost:{server.port}", **headers})
        answer = connection.getresponse()
        return answer.status, answer.read().decode(), answer.headers

    def test_page_and_its_files(self):
        with Server() as server:
            for path, kind, content in [("/", "text/html", "<title>mini-redis</title>"),
                                        ("/?from=bookmark", "text/html", "/status.js"),
                                        ("/status.css", "text/css", "--series"),
                                        ("/status.js", "text/javascript", "class Chart")]:
                status, body, headers = self.get(server, path)
                self.assertEqual(status, 200, path)
                self.assertTrue(headers["Content-Type"].startswith(kind), path)
                self.assertIn(content, body)
                self.assertIn("default-src 'none'", headers["Content-Security-Policy"])
            self.assertEqual(self.get(server, "/etc/passwd")[0], 404)

    def test_numbers(self):
        with Server("--appendonly", "yes", "--maxmemory", "100mb") as server, server.client() as c, \
                Server("--replicaof", "127.0.0.1", server.port) as copy:
            c.call("SET", "a-secret-key", "a-secret-value", "EX", 100)
            c.call("GET", "a-secret-key")
            c.call("GET", "missing")
            self.assertTrue(wait_until(lambda: "state=online" in c.info("slave0")))
            body = self.get(server, "/status.json")[1]
            self.assertNotIn("secret", body)
            status = json.loads(body)
            self.assertEqual([status[k] for k in ("keys", "expiring", "clients", "hits", "misses", "maxMemory")],
                             [1, 1, 1, 1, 1, 100 << 20])
            self.assertEqual({x["name"]: x["calls"] for x in status["commands"]}["get"], 2)
            self.assertGreater(status["log"]["size"], 0)
            self.assertEqual(status["replicas"][0]["address"], f"127.0.0.1:{copy.port}")
            status = json.loads(self.get(copy, "/status.json")[1])
            self.assertEqual(status["primary"]["address"], f"127.0.0.1:{server.port}")
            self.assertTrue(status["primary"]["connected"])
            self.assertNotIn("log", status)

    def test_only_for_local_names(self):
        """A website can make its own name point at 127.0.0.1, but not hide that name."""
        with Server() as server:
            for host in ("localhost", "LOCALHOST:6379", "127.0.0.1", f"192.168.1.5:{server.port}", "[::1]:6379"):
                self.assertEqual(self.get(server, "/status.json", Host=host)[0], 200, host)
            for host in ("evil.example", "localhost.evil.example", "127.0.0.1.evil.example:80", "", "1"):
                self.assertEqual(self.get(server, "/status.json", Host=host)[0], 403, host)

    def test_not_with_a_password_or_when_turned_off(self):
        with Server("--status-page", "no") as server, server.client() as c:
            self.assertEqual(self.get(server)[0], 404)
            c.call("CONFIG", "SET", "status-page", "yes")
            self.assertEqual(self.get(server)[0], 200)
            c.call("CONFIG", "SET", "requirepass", "secret")
            self.assertEqual(self.get(server, "/status.json")[0], 403)

    def test_request_in_pieces(self):
        with Server() as server, socket.create_connection(("127.0.0.1", server.port), timeout=20) as s:
            for byte in b"GET /status.json HTTP/1.1\r\nUser-Agent: x\r\nHost: localhost\r\n\r\n":
                s.sendall(bytes([byte]))
            self.assertTrue(s.makefile("rb").read().startswith(b"HTTP/1.1 200 OK\r\n"))

    def test_endless_request(self):
        with Server() as server, socket.create_connection(("127.0.0.1", server.port), timeout=20) as s:
            s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nX: " + b"x" * 20000)
            self.assertTrue(s.recv(100).startswith(b"HTTP/1.1 431 "))

    def test_a_key_may_look_like_a_path(self):
        with Server() as server, server.client() as c:
            c.call("SET", "/", "root")
            c.sock.sendall(b"GET /\r\n")
            self.assertEqual(c.read(), b"root")


if __name__ == "__main__":
    unittest.main()
