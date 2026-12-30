"""Starts servers and talks RESP to them, using only the standard library."""

import os
import resource
import shutil
import signal
import socket
import subprocess
import tempfile
import time

BINARY = os.environ.get("MINI_REDIS", "build/mini-redis")


class ReplyError(Exception):
    pass


def encode(*args):
    out = [b"*%d\r\n" % len(args)]
    for arg in args:
        data = arg if isinstance(arg, bytes) else str(arg).encode()
        out.append(b"$%d\r\n%s\r\n" % (len(data), data))
    return b"".join(out)


class Set(list):
    """A RESP3 set. The order of its members means nothing."""


class Push(list):
    """A RESP3 message that is not the reply to a command."""


class Client:
    def __init__(self, port, timeout=20, resp3=False):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.file = self.sock.makefile("rb")
        if resp3:
            self.call("HELLO", 3)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        self.file.close()
        self.sock.close()

    def send(self, *args):
        self.sock.sendall(encode(*args))

    def read(self):
        """One reply. Errors are returned, not raised, so pipelines stay in step."""
        line = self.file.readline()
        if not line.endswith(b"\r\n"):
            raise ConnectionError("connection closed")
        kind, rest = line[:1], line[1:-2]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            return ReplyError(rest.decode())
        if kind == b":":
            return int(rest)
        if kind == b"_":
            return None
        if kind == b",":
            return float(rest)
        if kind == b"%":
            return dict([(self.read(), self.read()) for _ in range(int(rest))])
        if kind == b"~":
            return Set(self.read() for _ in range(int(rest)))
        if kind == b">":
            return Push(self.read() for _ in range(int(rest)))
        if kind == b"=":
            return self.file.read(int(rest) + 2)[4:-2]
        if kind == b"$":
            size = int(rest)
            if size < 0:
                return None
            data = self.file.read(size + 2)
            if len(data) != size + 2:
                raise ConnectionError("connection closed")
            return data[:-2]
        if kind == b"*":
            size = int(rest)
            return None if size < 0 else [self.read() for _ in range(size)]
        raise ValueError(f"bad reply {line!r}")

    def call(self, *args):
        self.send(*args)
        reply = self.read()
        if isinstance(reply, ReplyError):
            raise reply
        return reply

    def pipeline(self, commands):
        self.sock.sendall(b"".join(encode(*c) for c in commands))
        return [self.read() for _ in commands]

    def info(self, field):
        for line in self.call("INFO").decode().splitlines():
            if line.startswith(field + ":"):
                return line.split(":", 1)[1]
        raise KeyError(field)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Server:
    """A server process in its own temporary directory, which survives restarts."""

    def __init__(self, *options, command=None, file_limit=None):
        self.command = command or [os.path.abspath(BINARY)]
        self.options = [str(o) for o in options]
        self.file_limit = file_limit
        self.port = free_port()
        self.dir = tempfile.mkdtemp(prefix="mini-redis-")
        self.log_path = os.path.join(self.dir, "log")
        self.process = None
        self.start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        elif self.process.returncode not in (0, -signal.SIGKILL):
            print(f"server exited with {self.process.returncode}:\n{self.log()[-5000:]}")
        self.process.wait()
        shutil.rmtree(self.dir, ignore_errors=True)

    @property
    def aof(self):
        return os.path.join(self.dir, "appendonly.aof")

    def log(self):
        with open(self.log_path) as f:
            return f.read()

    def spawn(self):
        def limit():
            if self.file_limit:
                hard = resource.getrlimit(resource.RLIMIT_FSIZE)[1]
                resource.setrlimit(resource.RLIMIT_FSIZE, (self.file_limit, hard))
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)  # get EFBIG instead

        with open(self.log_path, "a") as log:
            self.process = subprocess.Popen(
                [*self.command, "--port", str(self.port), *self.options],
                cwd=self.dir, stdout=log, stderr=log, preexec_fn=limit)

    def start(self):
        self.spawn()
        deadline = time.time() + 20
        while time.time() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(f"server exited with {self.process.returncode}:\n{self.log()}")
            try:
                with self.client() as c:
                    c.call("PING")
                return
            except ReplyError:
                return  # it wants a password
            except OSError:
                time.sleep(0.02)
        raise RuntimeError("server did not start:\n" + self.log())

    def client(self, **kwargs):
        return Client(self.port, **kwargs)

    def kill(self):
        self.process.kill()
        self.process.wait()

    def terminate(self):
        self.process.terminate()
        return self.process.wait(timeout=20)


def wait_until(condition, timeout=20):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if condition():
            return True
        time.sleep(0.02)
    return False
