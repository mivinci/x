#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Check single- and multi-session HTTP/3 with an independent curl client."""

import argparse
import json
import math
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from compare import serve


CASES = {
    "h3-hot": (1, 32, "echo", "size=1024", b"x" * 1024),
    "h3-four": (4, 8, "echo", "size=1024", b"x" * 1024),
    "h3-many": (8, 4, "echo", "size=1024", b"x" * 1024),
    "h3-compute": (8, 4, "compute", "seed=42", b"802374099654017066"),
}


def session(args, origin, count, streams, path, query):
    # A separate connection cache per process, capped at one QUIC session.
    # curl expands the range locally. The path always returns the same bytes.
    command = [
        args.curl, "--disable", "--http3-only", "--noproxy", "*", "--cacert", args.cert,
        "--silent", "--show-error", "--parallel", "--parallel-max", str(streams),
        "--parallel-max-host", "1", "--max-time", "15",
        "--write-out", "%{stderr}%{response_code} %{http_version} %{num_connects} "
                       "%{size_download} %{time_total}\\n",
        f"{origin}/{path}?id=[1-{count}]&{query}",
    ]
    return subprocess.run(command, capture_output=True, timeout=90, check=True)


def verify(response, count, expected):
    if response.stdout != expected * count:
        raise ValueError("HTTP/3 payload mismatch")
    times = []
    opened = 0
    for line in response.stderr.splitlines():
        status, version, connections, length, elapsed = line.split()
        if status != b"200" or version != b"3" or int(length) != len(expected):
            raise ValueError(f"invalid HTTP/3 response: {line!r}")
        opened += int(connections)
        times.append(float(elapsed) * 1e6)
    if len(times) != count or opened != 1:
        raise ValueError(f"got {len(times)} responses over {opened} sessions")
    return times


def run(args, workers, case):
    sessions, streams, path, query, expected = CASES[case]
    per_session = args.requests // sessions
    with serve(args.xpp, workers, [args.cert, args.key], http3=True) as (origin, usage):
        with ThreadPoolExecutor(sessions) as pool:
            start = time.monotonic()
            jobs = [pool.submit(session, args, origin, per_session, streams, path, query)
                    for _ in range(sessions)]
            responses = [job.result() for job in jobs]
            elapsed = time.monotonic() - start
    times = sorted(t for reply in responses for t in verify(reply, per_session, expected))
    result = dict(usage, runtime="XPP", workers=workers, Count=len(times), Errors=0,
                  ErrorPct=0, Connections=sessions, ReusePct=100 * (1 - sessions / len(times)),
                  RPS=len(times) / elapsed, Elapsed=elapsed, CPU_us=usage["CPU"] * 1e6 / len(times),
                  Warmup=0, concurrency=sessions * streams)
    for key, q in [("P50", .5), ("P95", .95), ("P99", .99), ("P999", .999)]:
        result[key] = times[math.ceil(len(times) * q) - 1]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ["curl", "xpp", "cert", "key"]:
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--workers", nargs="+", type=int, default=[1, 2, 4, 8])
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--requests", type=int, default=16384)
    parser.add_argument("--cases", choices=list(CASES), nargs="+", default=list(CASES))
    args = parser.parse_args()
    if args.requests < 32 or args.requests % 8 or min(args.workers) < 1 or args.repeat < 1:
        parser.error("use positive workers and repetitions and a multiple of 8 requests >= 32")
    for name in args.cases:
        for rep in range(args.repeat):
            for workers in args.workers:
                data = run(args, workers, name)
                print(json.dumps(dict(data, case=name, repeat=rep + 1)), flush=True)


if __name__ == "__main__":
    main()
