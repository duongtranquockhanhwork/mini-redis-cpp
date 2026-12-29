#!/usr/bin/env python3
"""Runs redis-benchmark against mini-redis and the installed redis-server.

Both servers get the same core and the load generator gets two others. Runs
alternate between the servers, which take turns at going first, so that drift
of the machine hits both. The median of the runs is reported.

usage: compare.py [--runs 3] [--requests 150000] [--aof]
"""

import argparse
import csv
import io
import os
import shutil
import statistics
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../tests/integration"))
from harness import BINARY, Server  # noqa: E402

COMMANDS = {
    "SET": ["SET", "key:__rand_int__", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"],
    "GET": ["GET", "key:__rand_int__"],
    "INCR": ["INCR", "counter:__rand_int__"],
    "LPUSH": ["LPUSH", "list", "value"],
    "HSET": ["HSET", "hash", "field:__rand_int__", "value"],
    "ZADD": ["ZADD", "zset", "__rand_int__", "member:__rand_int__"],
    "ZRANGE 100": ["ZRANGE", "zset", "0", "99"],
}


def bench(server, command, pipeline, requests):
    output = subprocess.run(
        ["taskset", "-c", "2,3", "redis-benchmark", "-p", str(server.port), "-c", "50", "-n", str(requests),
         "-P", str(pipeline), "-r", "100000", "--csv", *command],
        capture_output=True, text=True, check=True).stdout
    row = next(csv.DictReader(io.StringIO(output)))
    return float(row["rps"]), float(row["p99_latency_ms"])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--requests", type=int, default=150_000)
    parser.add_argument("--aof", action="store_true", help="appendonly yes, appendfsync everysec")
    options = parser.parse_args()

    aof = ["--appendonly", "yes" if options.aof else "no"]
    pin = ["taskset", "-c", "1"]
    with Server(*aof, command=[*pin, os.path.abspath(BINARY)]) as mine, \
            Server(*aof, command=[*pin, shutil.which("redis-server"), "--save", ""]) as redis:
        print("| pipeline | command | mini-redis req/s | Redis req/s | ratio | p99 ms (mini / Redis) |")
        print("|---:|---|---:|---:|---:|---:|")
        for pipeline in (1, 16):
            for name, command in COMMANDS.items():
                requests = options.requests * (4 if pipeline > 1 and name != "ZRANGE 100" else 1)
                samples = {mine: [], redis: []}
                for run in range(options.runs):
                    for server in (mine, redis) if run % 2 == 0 else (redis, mine):
                        samples[server].append(bench(server, command, pipeline, requests))
                a, b = ([statistics.median(column) for column in zip(*samples[s])] for s in (mine, redis))
                print(f"| {pipeline} | {name} | {a[0]:,.0f} | {b[0]:,.0f} | {a[0] / b[0]:.2f} "
                      f"| {a[1]:.2f} / {b[1]:.2f} |", flush=True)


if __name__ == "__main__":
    main()
